//! Two independent eight-lane dots per 512-bit accumulator. Quantized
//! projection weights are interleaved once, in place, while loading. The
//! shared token matrix remains row-major for random token lookup.
use super::{checkpoint, Cancelled, Gemm};
use crate::{weights::Pairs, SentenceModel, Tensor};
use std::arch::x86_64::*;

#[cfg(test)]
thread_local! {
    static FORCE_AVX2: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

#[inline]
pub(crate) fn available() -> bool {
    #[cfg(test)]
    if FORCE_AVX2.with(std::cell::Cell::get) {
        return false;
    }
    super::avx2_available()
        && std::is_x86_feature_detected!("avx512f")
        && std::is_x86_feature_detected!("avx512dq")
}

pub(crate) fn prepare_blocks(mut model: SentenceModel) -> SentenceModel {
    if available() {
        let mut scratch = Vec::new();
        let width = model.config.n_embd;
        for block in &mut model.blocks {
            for (matrix, inputs) in [
                (&mut block.qkv_weight, width),
                (&mut block.proj_weight, width),
                (&mut block.fc_weight, width),
                (&mut block.out_weight, 4 * width),
            ] {
                pack(&mut matrix.inner, inputs, &mut scratch);
            }
        }
    }
    model
}

// One 64-byte group corresponds to eight source rows at eight input
// positions. Pack row 0 next to row 4, 1 next to 5, etc. so that each
// half of a 16-byte load feeds one independent dot. Reuse a single group
// of eight rows as scratch. Decoder and per-output scales are unchanged.
fn pack(tensor: &mut Tensor, width: usize, scratch: &mut Vec<i8>) {
    let Tensor::Quantized { values, scales } = tensor else {
        return;
    };
    if width == 0
        || width % 8 != 0
        || scales.is_empty()
        || scales.len() % 8 != 0
        || width.checked_mul(scales.len()) != Some(values.len())
    {
        return;
    }
    scratch.resize(8 * width, 0);
    for dst in values.chunks_exact_mut(8 * width) {
        scratch.copy_from_slice(dst);
        for (index, group) in dst.chunks_exact_mut(64).enumerate() {
            for c in 0..4 {
                let first = c * width + index * 8;
                let second = first + 4 * width;
                group[c * 16..c * 16 + 8].copy_from_slice(&scratch[first..first + 8]);
                group[c * 16 + 8..c * 16 + 16].copy_from_slice(&scratch[second..second + 8]);
            }
        }
    }
    *tensor = Tensor::Pairs(Pairs {
        values: std::mem::take(values),
        scales: std::mem::take(scales),
        width,
    })
}

// Two independent 4x8 reductions, computing one output per f32 lane.
// First transpose each 128-bit quad, then group corresponding quads of
// the low and high halves into two ymm values. Keep the initial +0.0.
#[inline]
#[target_feature(enable = "avx512f,avx512dq")]
unsafe fn reduce(sums: [__m512; 4]) -> __m256 {
    let a = _mm512_unpacklo_ps(sums[0], sums[1]);
    let b = _mm512_unpackhi_ps(sums[0], sums[1]);
    let c = _mm512_unpacklo_ps(sums[2], sums[3]);
    let d = _mm512_unpackhi_ps(sums[2], sums[3]);
    let vs = [
        _mm512_shuffle_ps::<0x44>(a, c),
        _mm512_shuffle_ps::<0xee>(a, c),
        _mm512_shuffle_ps::<0x44>(b, d),
        _mm512_shuffle_ps::<0xee>(b, d),
    ]
    .map(|v| _mm512_shuffle_f32x4::<0xd8>(v, v));
    let mut total = _mm256_setzero_ps();
    for v in vs {
        total = _mm256_add_ps(total, _mm512_castps512_ps256(v));
    }
    for v in vs {
        total = _mm256_add_ps(total, _mm512_extractf32x8_ps::<1>(v));
    }
    total
}

impl Gemm<'_> {
    #[target_feature(enable = "avx512f,avx512dq")]
    pub(super) unsafe fn wide<const PAIRED: bool>(
        &self,
        rows: usize,
        out: &mut [f32],
        cancel: &dyn Fn() -> bool,
    ) -> Result<(), Cancelled> {
        for first in (0..self.outputs).step_by(32) {
            let mut base = 0;
            while rows - base >= 4 {
                self.col_pairs::<4, PAIRED>(first, base, out, cancel)?;
                base += 4;
            }
            match rows - base {
                3 => self.col_pairs::<3, PAIRED>(first, base, out, cancel)?,
                2 => self.col_pairs::<2, PAIRED>(first, base, out, cancel)?,
                1 => self.col_pairs::<1, PAIRED>(first, base, out, cancel)?,
                _ => {}
            }
        }
        Ok(())
    }
    // At most 4 rows x 4 output pairs = 16 independent accumulators,
    // leaving registers for input broadcasts, weights and reduction.
    #[target_feature(enable = "avx512f,avx512dq")]
    unsafe fn col_pairs<const R: usize, const PAIRED: bool>(
        &self,
        first: usize,
        base: usize,
        out: &mut [f32],
        cancel: &dyn Fn() -> bool,
    ) -> Result<(), Cancelled> {
        let width = self.width;
        let end = first.saturating_add(32).min(self.outputs);
        checkpoint(cancel)?;
        for j in (first..end).step_by(8) {
            let mut sums = [[_mm512_setzero_ps(); 4]; R];
            for k in (0..width).step_by(8) {
                let mut inputs = [_mm512_setzero_ps(); R];
                for (r, x) in inputs.iter_mut().enumerate() {
                    let ptr = self.x.as_ptr().add((base + r) * width + k);
                    *x = _mm512_broadcast_f32x8(_mm256_loadu_ps(ptr));
                }
                for (c, channel) in (j..j + 4).enumerate() {
                    let packed = if PAIRED {
                        let ptr = self.weights.as_ptr().add(j * width + 8 * k + c * 16);
                        _mm_loadu_si128(ptr.cast())
                    } else {
                        let ptr = self.weights.as_ptr().add(channel * width + k);
                        let low = _mm_loadl_epi64(ptr.cast());
                        let high = _mm_loadl_epi64(ptr.add(4 * width).cast());
                        _mm_unpacklo_epi64(low, high)
                    };
                    let w = _mm512_cvtepi32_ps(_mm512_cvtepi8_epi32(packed));
                    for (r, x) in inputs.iter().enumerate() {
                        sums[r][c] = _mm512_add_ps(sums[r][c], _mm512_mul_ps(*x, w));
                    }
                }
            }
            for (r, &v) in sums.iter().enumerate() {
                let mut total = reduce(v);
                total = _mm256_mul_ps(total, _mm256_loadu_ps(self.scales.as_ptr().add(j)));
                if !self.bias.is_empty() {
                    total = _mm256_add_ps(total, _mm256_loadu_ps(self.bias.as_ptr().add(j)));
                }
                _mm256_storeu_ps(out.as_mut_ptr().add((base + r) * self.outputs + j), total);
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{linear_into_checked, Matrix, Reranker};
    use std::env;
    use std::sync::Arc;

    fn check_eq(a: &[f32], b: &[f32]) {
        assert_eq!(a.len(), b.len());
        for (i, (&x, &y)) in a.iter().zip(b).enumerate() {
            assert_eq!(x.to_bits(), y.to_bits(), "component {i}: {x} vs {y}");
        }
    }

    fn quantized(width: usize, outputs: usize) -> Tensor {
        Tensor::Quantized {
            values: (0..outputs * width)
                .map(|i| ((i + 17) * (i + 29) * 31 % 256) as u8 as i8)
                .collect(),
            scales: (0..outputs)
                .map(|i| (1. + (i % 4096) as f32) / 517.)
                .collect(),
        }
    }

    #[test]
    fn packed_and_unpacked_match_avx2_and_scalar_including_unaligned_tails() {
        let mut scratch = Vec::new();
        for (width, outputs) in [
            (8, 8),
            (24, 16),
            (64, 24),
            (192, 32),
            (256, 40),
            (384, 56),
            (448, 72),
            (1024, 8),
            (1536, 8),
            (1792, 40),
        ] {
            let plain = Matrix {
                inner: quantized(width, outputs),
            };
            let mut packed = Matrix {
                inner: quantized(width, outputs),
            };
            let Tensor::Quantized { values, scales } = &packed.inner else {
                unreachable!()
            };
            let ptrs = (values.as_ptr(), scales.as_ptr());
            pack(&mut packed.inner, width, &mut scratch);
            let Tensor::Pairs(p) = &packed.inner else {
                panic!("not packed")
            };
            assert_eq!(ptrs, (p.values.as_ptr(), p.scales.as_ptr()));
            assert_eq!(scratch.len(), 8 * width);
            for rows in 1..14 {
                let a: Vec<f32> = (0..1 + width * rows)
                    .map(|i| ((i * 37 % 101) as f32 - 50.) / 31.)
                    .collect();
                let b: Vec<f32> = (0..=outputs).map(|i| (i as f32 - 5.) / 13.).collect();
                let x = &a[1..];
                for bias in [&b[1..], &[]] {
                    let run = |matrix: &Matrix, force: bool| {
                        let mut out = vec![f32::NAN; 1 + rows * outputs];
                        FORCE_AVX2.with(|v| v.set(force));
                        linear_into_checked(
                            x,
                            matrix,
                            bias,
                            width,
                            outputs,
                            &mut out[1..],
                            &|| false,
                        )
                        .unwrap();
                        FORCE_AVX2.with(|v| v.set(false));
                        assert!(out[0].is_nan());
                        out
                    };
                    let expected = run(&plain, true);
                    for (row, source) in x.chunks_exact(width).enumerate() {
                        for ch in 0..outputs {
                            let mut value = plain.dot_row(source, ch, width);
                            assert_eq!(
                                value.to_bits(),
                                packed.dot_row(source, ch, width).to_bits()
                            );
                            if !bias.is_empty() {
                                value += bias[ch];
                            }
                            assert_eq!(expected[1 + row * outputs + ch].to_bits(), value.to_bits());
                        }
                    }
                    check_eq(&expected[1..], &run(&plain, false)[1..]);
                    check_eq(&expected[1..], &run(&packed, false)[1..]);
                    if rows == 5 {
                        check_eq(&expected[1..], &run(&packed, true)[1..]);
                    }
                }
            }
        }
    }

    #[test]
    fn partial_panels_stay_row_major_and_cancel_is_polled_per_tile() {
        for (width, outputs) in [(1, 8), (8, 3), (9, 8), (0, 8), (256, 10)] {
            let mut weight = quantized(width, outputs);
            pack(&mut weight, width, &mut Vec::new());
            assert!(matches!(weight, Tensor::Quantized { .. }));
        }
        if !available() {
            return;
        }
        let mut packed = Matrix {
            inner: quantized(256, 64),
        };
        pack(&mut packed.inner, 256, &mut Vec::new());
        let mut out = [f32::NAN; 5 * 64];
        let calls = std::cell::Cell::new(0);
        let result = linear_into_checked(&[1.; 5 * 256], &packed, &[], 256, 64, &mut out, &|| {
            calls.set(calls.get() + 1);
            calls.get() == 3
        });
        assert_eq!(result, Err(Cancelled));
        assert!(out[31].is_finite());
        assert!(out[32].is_nan());
        assert!(out[4 * 64].is_nan());
    }

    #[test]
    #[ignore = "set MSIME_MODEL_DIR to the four released models"]
    fn real_models_vector_equivalence() {
        let dir = std::path::PathBuf::from(env::var_os("MSIME_MODEL_DIR").unwrap());
        for file in [
            "sentence-model.safetensors",
            "sentence-model-desktop.safetensors",
            "rerank-6x256.safetensors",
            "rerank-8x448.safetensors",
        ] {
            let bytes = std::fs::read(dir.join(file)).unwrap();
            let run = |force: bool| {
                FORCE_AVX2.with(|v| v.set(force));
                let model = Arc::new(SentenceModel::load(&bytes).unwrap());
                assert!(matches!(model.token.inner, Tensor::Quantized { .. }));
                for block in &model.blocks {
                    for m in [
                        &block.qkv_weight,
                        &block.proj_weight,
                        &block.fc_weight,
                        &block.out_weight,
                    ] {
                        assert_eq!(matches!(m.inner, Tensor::Pairs(_)), available());
                    }
                }
                let mut r = Reranker::new(model.clone());
                let mut values = Vec::new();
                let mut picks = Vec::new();
                let long = "这是一段保留标点的上文。".repeat(8);
                for context in ["", "你说，", long.as_str()] {
                    values.extend(model.next_log_probabilities(context));
                    r.prefill_cancellable(context, &|| false).unwrap();
                    for words in [
                        &["台湾", "太晚"][..],
                        &["明天天气", "明天田七", "明天的天气"][..],
                        &["网络", "王洛", "网路", "忘了", "汪罗"][..],
                        &["台湾", "太晚"][..],
                    ] {
                        let priors: Vec<_> = (0..words.len()).map(|i| i as f64 * 0.0625).collect();
                        let (winner, margin) = r
                            .rank_with_margin_cancellable(context, words, &priors, &|| false)
                            .unwrap();
                        picks.push((winner, margin.to_bits()));
                        values.extend(r.log_probabilities(context, words));
                    }
                }
                FORCE_AVX2.with(|v| v.set(false));
                (values, picks, r.stats())
            };
            let (a, p, stats) = run(true);
            let (b, q, new_stats) = run(false);
            check_eq(&a, &b);
            assert_eq!(p, q);
            assert_eq!(stats, new_stats);
            println!(
                "{file} packed={} values={} picks={}",
                available(),
                a.len(),
                p.len()
            );
        }
    }
}
