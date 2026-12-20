//! Quantized projections. SIMD lanes follow scalar dot_i8 exactly, including
//! its horizontal sum order. Do not substitute FMA or a tree reduction.
use crate::{checkpoint, dot_i8, Cancelled};
#[cfg(all(target_arch = "x86_64", feature = "avx512"))]
#[allow(clippy::incompatible_msrv)]
mod avx512;
#[cfg(all(target_arch = "x86_64", feature = "avx512"))]
pub(super) use avx512::available as pairs_available;
#[cfg(all(target_arch = "x86_64", feature = "avx512"))]
pub(super) use avx512::prepare_blocks;

#[inline]
pub(super) fn avx2_available() -> bool {
    #[cfg(target_arch = "x86_64")]
    {
        std::is_x86_feature_detected!("avx2")
    }
    #[cfg(not(target_arch = "x86_64"))]
    {
        false
    }
}

struct Gemm<'a> {
    x: &'a [f32],
    weights: &'a [i8],
    scales: &'a [f32],
    width: usize,
    outputs: usize,
    bias: &'a [f32],
}

#[allow(clippy::too_many_arguments)]
pub(super) fn linear_i8<const PAIRED: bool>(
    x: &[f32],
    weights: &[i8],
    scales: &[f32],
    width: usize,
    outputs: usize,
    bias: &[f32],
    out: &mut [f32],
    cancel: &dyn Fn() -> bool,
) -> Result<(), Cancelled> {
    assert!(width != 0 && x.len() % width == 0);
    let rows = x.len() / width;
    assert!(weights.len() >= outputs.checked_mul(width).unwrap());
    assert!(scales.len() >= outputs && (bias.is_empty() || bias.len() >= outputs));
    assert!(out.len() >= rows.checked_mul(outputs).unwrap());
    let g = Gemm {
        x,
        weights,
        scales,
        width,
        outputs,
        bias,
    };
    #[cfg(all(target_arch = "x86_64", feature = "avx512"))]
    if width % 8 == 0 && outputs % 8 == 0 && avx512::available() {
        // SAFETY: validated slices cover all the inputs and channels.
        // Complete groups of eight guarantee all loads stay in bounds.
        return unsafe { g.wide::<PAIRED>(rows, out, cancel) };
    }
    // A paired matrix is unpacked by the portable path if necessary.
    assert!(!PAIRED);
    #[cfg(target_arch = "x86_64")]
    if avx2_available() && outputs >= 4 && width >= 8 {
        // SAFETY: the checked dimensions cover all input/weight/output
        // rows. Each call gets only full rows; the last one is specialized.
        unsafe {
            if rows == 1 && width % 8 == 0 && outputs % 4 == 0 {
                return g.single_avx2(out, cancel);
            }
            // Process a small output panel for all inputs before streaming
            // more weights. A 32-channel vocabulary panel fits in L1.
            for first in (0..outputs).step_by(32) {
                let mut start = 0;
                while rows - start >= 4 {
                    g.tile::<4, 2>(first, start, out, cancel)?;
                    start += 4;
                }
                match rows - start {
                    3 => g.tile::<3, 4>(first, start, out, cancel)?,
                    2 => g.tile::<2, 4>(first, start, out, cancel)?,
                    1 => g.tile::<1, 4>(first, start, out, cancel)?,
                    _ => {}
                }
            }
        }
        return Ok(());
    }
    for row in 0..rows {
        g.scalar_from(row, 0, out, cancel)?;
    }
    Ok(())
}

impl Gemm<'_> {
    // Single-row projection. Four adjacent outputs share a load of x.
    // Called only for full eight-lane inputs and full four-channel tiles.
    #[cfg(target_arch = "x86_64")]
    #[target_feature(enable = "avx2")]
    unsafe fn single_avx2(
        &self,
        out: &mut [f32],
        cancel: &dyn Fn() -> bool,
    ) -> Result<(), Cancelled> {
        use std::arch::x86_64::*;
        let width = self.width;
        for j in (0..self.outputs).step_by(4) {
            if j % 32 == 0 {
                checkpoint(cancel)?;
            }
            let mut sums = [_mm256_setzero_ps(); 4];
            for k in (0..width).step_by(8) {
                let x = _mm256_loadu_ps(self.x.as_ptr().add(k));
                for (col, s) in sums.iter_mut().enumerate() {
                    let p = self.weights.as_ptr().add((j + col) * width + k);
                    let w = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_loadl_epi64(p.cast())));
                    *s = _mm256_add_ps(*s, _mm256_mul_ps(w, x));
                }
            }
            // Transpose four 8-lane partial sums to [lane][output].
            // Each add now advances all four dot products by one lane,
            // preserving the scalar 0..8 summation order (including +0).
            let lo = _mm256_unpacklo_ps(sums[0], sums[1]);
            let hi = _mm256_unpackhi_ps(sums[0], sums[1]);
            let lo2 = _mm256_unpacklo_ps(sums[2], sums[3]);
            let hi2 = _mm256_unpackhi_ps(sums[2], sums[3]);
            let vs = [
                _mm256_shuffle_ps::<0x44>(lo, lo2),
                _mm256_shuffle_ps::<0xee>(lo, lo2),
                _mm256_shuffle_ps::<0x44>(hi, hi2),
                _mm256_shuffle_ps::<0xee>(hi, hi2),
            ];
            let mut total = _mm_setzero_ps();
            for v in vs {
                total = _mm_add_ps(total, _mm256_castps256_ps128(v));
            }
            for v in vs {
                total = _mm_add_ps(total, _mm256_extractf128_ps::<1>(v));
            }
            total = _mm_mul_ps(total, _mm_loadu_ps(self.scales.as_ptr().add(j)));
            if !self.bias.is_empty() {
                total = _mm_add_ps(total, _mm_loadu_ps(self.bias.as_ptr().add(j)));
            }
            _mm_storeu_ps(out.as_mut_ptr().add(j), total);
        }
        Ok(())
    }

    #[inline]
    fn store(&self, out: &mut [f32], row: usize, j: usize, sum: f32) {
        let value = sum * self.scales[j];
        out[row * self.outputs + j] = if self.bias.is_empty() {
            value
        } else {
            value + self.bias[j]
        };
    }

    fn scalar_from(
        &self,
        row: usize,
        first: usize,
        out: &mut [f32],
        cancel: &dyn Fn() -> bool,
    ) -> Result<(), Cancelled> {
        let k = self.width;
        let input = &self.x[row * k..(row + 1) * k];
        for j in first..self.outputs {
            if j & 63 == 0 {
                checkpoint(cancel)?;
            }
            let sum = dot_i8(input, &self.weights[j * k..(j + 1) * k]);
            self.store(out, row, j, sum);
        }
        Ok(())
    }

    // A 4x2 tile keeps eight independent sums in registers. For 1-3
    // remaining input rows, widen the tile to 4 channels to use the same
    // loads across more outputs. No transposed copy of the model needed.
    #[cfg(target_arch = "x86_64")]
    #[target_feature(enable = "avx2")]
    unsafe fn tile<const R: usize, const C: usize>(
        &self,
        first: usize,
        base: usize,
        out: &mut [f32],
        cancel: &dyn Fn() -> bool,
    ) -> Result<(), Cancelled> {
        use std::arch::x86_64::*;
        let width = self.width;
        let end = first.saturating_add(32).min(self.outputs);
        let tiled = end / C * C;
        let aligned = width / 8 * 8;
        checkpoint(cancel)?;
        for j in (first..tiled).step_by(C) {
            let mut sums = [[_mm256_setzero_ps(); C]; R];
            for k in (0..aligned).step_by(8) {
                // Unaligned starts are valid. k+8 never exceeds width.
                let mut inputs = [_mm256_setzero_ps(); R];
                for (row, x) in inputs.iter_mut().enumerate() {
                    *x = _mm256_loadu_ps(self.x.as_ptr().add((base + row) * width + k));
                }
                for (col, channel) in (j..j + C).enumerate() {
                    let ptr = self.weights.as_ptr().add(channel * width + k);
                    let w = _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(_mm_loadl_epi64(ptr.cast())));
                    for (row, x) in inputs.iter().enumerate() {
                        sums[row][col] = _mm256_add_ps(sums[row][col], _mm256_mul_ps(*x, w));
                    }
                }
            }
            for (r, group) in sums.iter().enumerate() {
                for (col, &acc) in group.iter().enumerate() {
                    let mut lanes = [0.; 8];
                    _mm256_storeu_ps(lanes.as_mut_ptr(), acc);
                    let mut sum = lanes.iter().sum::<f32>();
                    for k in aligned..width {
                        sum += self.x[(base + r) * width + k]
                            * f32::from(self.weights[(j + col) * width + k]);
                    }
                    self.store(out, base + r, j + col, sum);
                }
            }
        }
        if tiled < end {
            for row in base..base + R {
                self.scalar_from(row, tiled, out, cancel)?;
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn batch_matches_scalar_bits_including_unaligned_tails() {
        for width in [1, 4, 7, 8, 9, 31, 64, 192, 256, 384, 448, 768, 1536, 1792] {
            for (rows, outputs) in [
                (1, 4),
                (1, 96),
                (2, 7),
                (3, 8),
                (4, 3),
                (8, 19),
                (16, 32),
                (6, 37),
                (7, 65),
            ] {
                let x: Vec<f32> = (0..rows * width)
                    .map(|i| ((i * 37 % 101) as f32 - 50.) / 31.)
                    .collect();
                let w: Vec<i8> = (0..outputs * width)
                    .map(|i| (i * 29 % 256) as u8 as i8)
                    .collect();
                let scale: Vec<_> = (0..outputs).map(|i| (i + 1) as f32 / 517.).collect();
                for bias in [&[][..], &scale[..]] {
                    let mut out = vec![f32::NAN; rows * outputs];
                    linear_i8::<false>(&x, &w, &scale, width, outputs, bias, &mut out, &|| false)
                        .unwrap();
                    for (row, src) in x.chunks_exact(width).enumerate() {
                        for (j, channel) in w.chunks_exact(width).enumerate() {
                            let mut expected = dot_i8(src, channel) * scale[j];
                            if !bias.is_empty() {
                                expected += bias[j];
                            }
                            assert_eq!(
                                out[row * outputs + j].to_bits(),
                                expected.to_bits(),
                                "width={width}, rows={rows}, row={row}, col={j}"
                            );
                        }
                    }
                }
            }
        }
    }

    #[test]
    #[cfg(target_arch = "x86_64")]
    fn interrupted_single_row_stops_before_the_second_panel() {
        let mut out = [f32::NAN; 64];
        let polls = std::cell::Cell::new(0);
        let result = linear_i8::<false>(
            &[1.; 448],
            &vec![2; 64 * 448],
            &[0.5; 64],
            448,
            64,
            &[],
            &mut out,
            &|| {
                polls.set(polls.get() + 1);
                polls.get() == 2
            },
        );
        if std::is_x86_feature_detected!("avx2") {
            assert_eq!(result, Err(Cancelled));
            assert_eq!(out[31], 448.);
            assert!(out[32].is_nan());
        }
    }

    #[test]
    fn interrupted_projection_stops_inside_first_tile() {
        let mut out = vec![f32::NAN; 3 * 256];
        let polls = std::cell::Cell::new(0);
        let result = linear_i8::<false>(
            &[1.; 3 * 448],
            &vec![2; 256 * 448],
            &[0.5; 256],
            448,
            256,
            &[],
            &mut out,
            &|| {
                polls.set(polls.get() + 1);
                polls.get() == 2
            },
        );
        assert_eq!(result, Err(Cancelled));
        assert_eq!(out[0], 448.);
        assert!(out[255].is_nan());
    }
}
