//! Portable row blocking adapted from chinese-ime-lm/reference/src/lib.rs at
//! 0b36d3fcdf524fc3388e7713839ec4530ad1304e (Apache-2.0).
//! Local changes: cancellable tiles, optional bias, reentrant per-thread scratch.

use super::{checkpoint, dot, Cancelled, Matrix, Tensor};
use std::cell::Cell;

const ROW_BLOCK: usize = 8;
const HALF_BLOCK: usize = ROW_BLOCK / 2;
// One tile covers the widest released projection (4 * 448). Wider inputs
// keep the same sums alive across checkpoints.
const TILE: usize = 2048;

#[derive(Default)]
struct LinearScratch {
    transposed: Vec<f32>,
    row: Vec<f32>,
}

thread_local! {
    static SCRATCH: Cell<LinearScratch> = const { Cell::new(LinearScratch {
        transposed: Vec::new(), row: Vec::new(),
    }) };
}

fn row_blocks(rows: usize) -> impl Iterator<Item = (usize, usize)> + Clone {
    let full = rows / ROW_BLOCK;
    let half = usize::from(rows % ROW_BLOCK >= HALF_BLOCK);
    (0..full)
        .map(|block| (block * ROW_BLOCK, ROW_BLOCK))
        .chain((0..half).map(move |_| (full * ROW_BLOCK, HALF_BLOCK)))
}

/// The eight accumulators of each row follow the same order as scalar dot.
/// Only independent rows are interleaved, so the compiler may vectorize them.
#[inline(never)]
fn dot_block<const R: usize>(
    block: &[f32],
    weights: &[f32],
    cancel: &dyn Fn() -> bool,
) -> Result<[f32; R], Cancelled> {
    const LANES: usize = 8;
    let mut partial = [[0.0f32; R]; LANES];
    for (tile, (x, w)) in block.chunks(TILE * R).zip(weights.chunks(TILE)).enumerate() {
        if tile != 0 {
            checkpoint(cancel)?;
        }
        for (inputs, weights) in x.chunks_exact(LANES * R).zip(w.chunks_exact(LANES)) {
            for lane in 0..LANES {
                let weight = weights[lane];
                for row in 0..R {
                    partial[lane][row] += inputs[lane * R + row] * weight;
                }
            }
        }
    }
    let tail = weights.len() / LANES * LANES;
    let mut dots = [0.0f32; R];
    for (row, value) in dots.iter_mut().enumerate() {
        let lanes: [f32; LANES] = std::array::from_fn(|lane| partial[lane][row]);
        let mut sum = lanes.iter().sum::<f32>();
        for (input, weight) in weights.iter().enumerate().skip(tail) {
            sum += block[input * R + row] * weight;
        }
        *value = sum;
    }
    Ok(dots)
}

pub(super) fn linear_blocked(
    x: &[f32],
    w: &Matrix,
    bias: &[f32],
    inputs: usize,
    outputs: usize,
    out: &mut [f32],
    cancel: &dyn Fn() -> bool,
) -> Result<(), Cancelled> {
    assert!(inputs != 0 && x.len() % inputs == 0);
    let rows = x.len() / inputs;
    assert!(out.len() >= rows.checked_mul(outputs).unwrap());
    assert!(bias.is_empty() || bias.len() >= outputs);
    checkpoint(cancel)?;
    if rows == 0 || outputs == 0 {
        return Ok(());
    }
    // A cancellation hook can run another projection. Leave a fresh workspace
    // in the slot and return our buffers even when cancellation exits early.
    let mut scratch = SCRATCH.with(Cell::take);
    let result = (|| {
        let blocks = row_blocks(rows);
        let blocked = rows / HALF_BLOCK * HALF_BLOCK;
        let LinearScratch { transposed, row } = &mut scratch;
        // Transpose only full blocks. Reuse initialized storage on later calls.
        transposed.reserve((blocked * inputs).saturating_sub(transposed.len()));
        for (start, size) in blocks.clone() {
            for first in (0..inputs).step_by(TILE) {
                checkpoint(cancel)?;
                let end = (first + TILE).min(inputs);
                let range = start * inputs + first * size..start * inputs + end * size;
                if transposed.len() < range.end {
                    transposed.resize(range.end, 0.0);
                }
                let target = &mut transposed[range];
                for r in 0..size {
                    let base = (start + r) * inputs;
                    for (i, &value) in x[base + first..base + end].iter().enumerate() {
                        target[i * size + r] = value;
                    }
                }
            }
        }
        for index in 0..outputs {
            checkpoint(cancel)?;
            let span = index * inputs..(index + 1) * inputs;
            let (weights, scale) = match &w.inner {
                Tensor::Float(values) => (&values[span], None),
                #[cfg(all(target_arch = "x86_64", feature = "avx512"))]
                Tensor::Pairs(p) => {
                    row.clear();
                    row.extend(p.row(index).map(f32::from));
                    (row.as_slice(), Some(p.scales[index]))
                }
                Tensor::Quantized { values, scales } => {
                    row.clear();
                    for tile in values[span].chunks(TILE) {
                        checkpoint(cancel)?;
                        row.extend(tile.iter().map(|&value| f32::from(value)));
                    }
                    (row.as_slice(), Some(scales[index]))
                }
            };
            let mut store = |r: usize, sum: f32| {
                let value = scale.map_or(sum, |s| sum * s);
                out[r * outputs + index] = if bias.is_empty() {
                    value
                } else {
                    value + bias[index]
                };
            };
            for (start, size) in blocks.clone() {
                checkpoint(cancel)?;
                let block = &transposed[start * inputs..(start + size) * inputs];
                let mut dots = [0.0f32; ROW_BLOCK];
                if size == ROW_BLOCK {
                    dots = dot_block::<ROW_BLOCK>(block, weights, cancel)?;
                } else {
                    dots[..HALF_BLOCK]
                        .copy_from_slice(&dot_block::<HALF_BLOCK>(block, weights, cancel)?);
                }
                for (r, &sum) in dots[..size].iter().enumerate() {
                    store(start + r, sum);
                }
            }
            for r in blocked..rows {
                let source = &x[r * inputs..(r + 1) * inputs];
                let sum = if inputs <= TILE {
                    dot(source, weights)
                } else {
                    dot_block::<1>(source, weights, cancel)?[0]
                };
                store(r, sum);
            }
        }
        Ok(())
    })();
    SCRATCH.with(|slot| slot.set(scratch));
    result
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn blocked_projections_match_scalar_bits_with_and_without_bias() {
        let outputs = 7;
        let samples = |i: usize| ((i * 137 % 353) as f32 - 171.0) / 37.0;
        let bias: Vec<_> = (0..outputs).map(samples).collect();
        for width in [1, 7, 8, 9, 17, 256, 448, 1792, TILE + 11] {
            let n = outputs * width;
            let scales: Vec<_> = (1..=outputs).map(|i| i as f32 / 113.0).collect();
            let x: Vec<_> = (0..23 * width).map(samples).collect();
            for inner in [
                Tensor::Float((1..=n).map(samples).collect()),
                Tensor::Quantized {
                    values: (0..n).map(|i| (i * 87) as i8).collect(),
                    scales,
                },
            ] {
                let w = Matrix { inner };
                for rows in [1, 3, 4, 5, 6, 7, 8, 9, 12, 16, 23] {
                    let input = &x[..rows * width];
                    for b in [bias.as_slice(), &[]] {
                        let mut out = vec![f32::NAN; rows * outputs + 1];
                        linear_blocked(input, &w, b, width, outputs, &mut out, &|| false).unwrap();
                        for (r, source) in input.chunks_exact(width).enumerate() {
                            for j in 0..outputs {
                                let v = w.dot_row(source, j, width);
                                let expected = if b.is_empty() { v } else { v + b[j] };
                                assert_eq!(out[r * outputs + j].to_bits(), expected.to_bits());
                            }
                        }
                        assert!(out[rows * outputs].is_nan());
                    }
                }
            }
        }
    }

    #[test]
    fn cancellation_can_reenter_and_the_next_call_recovers() {
        let w = Matrix {
            inner: Tensor::Float(vec![1.0; 64]),
        };
        let input = [1.0; 64];
        let mut out = [0.0; 64];
        let checks = Cell::new(0);
        let cancel = || {
            checks.set(checks.get() + 1);
            if checks.get() == 6 {
                let mut nested = [0.0; 64];
                linear_blocked(&input, &w, &[], 8, 8, &mut nested, &|| false).unwrap();
                assert_eq!(nested, [8.0; 64]);
                return true;
            }
            false
        };
        assert_eq!(
            linear_blocked(&input, &w, &[], 8, 8, &mut out, &cancel),
            Err(Cancelled)
        );
        assert_eq!(checks.get(), 6);
        linear_blocked(&input, &w, &[], 8, 8, &mut out, &|| false).unwrap();
        assert_eq!(out, [8.0; 64]);
    }
}
