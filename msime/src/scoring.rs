//! Both workers receive the same immutable candidate plan. Token coverage and
//! model context limits are deliberately checked by each worker independently.
use super::{CandidateFacts, Request, Reranker};
use chinese_ime_lm::Cancelled;
use std::sync::Arc;

#[derive(PartialEq, Eq, Debug)]
struct Candidate {
    original: usize,
    length: usize,
    first: usize,
}

#[derive(PartialEq, Eq, Debug)]
pub(crate) struct Prepared {
    pub raw: Request,
    eligible: Vec<Candidate>,
}

pub(crate) type Plan = Arc<Prepared>;
pub(crate) type Decision = (Option<usize>, f64);

impl Request {
    pub(crate) fn prepare(self) -> Plan {
        // At most 64 rows. Keep duplicates' positions and priors: they used
        // to count towards the nine-slot limit and may carry different evidence.
        let mut eligible: Vec<Candidate> = Vec::with_capacity(self.texts.len());
        if self.evidence.is_some() {
            let mut seen = std::collections::HashMap::new();
            for (i, text) in self.texts.iter().enumerate() {
                if self.facts[i] != (true, false) || text.is_empty() {
                    continue;
                }
                let first = *seen.entry(text.as_str()).or_insert(i);
                eligible.push(Candidate {
                    original: i,
                    length: text.chars().take(256).count(),
                    first,
                });
            }
        }
        Arc::new(Prepared {
            raw: self,
            eligible,
        })
    }
}

impl Prepared {
    pub fn has_choice(&self) -> bool {
        self.raw.evidence.is_none()
            || (self.eligible.first().is_some_and(|c| c.original == 0) && self.eligible.len() >= 2)
    }

    pub fn small_pool(&self) -> bool {
        self.eligible.len() <= 4 && self.eligible.iter().all(|c| c.length <= 4)
    }

    /// Filter vocabulary first, count the first nine usable entries, then
    /// keep the strongest evidence for each surface form. On ties retain
    /// the earlier object and preserve ordering among different objects.
    fn subset(&self, capacity: usize, known: impl Fn(&str) -> bool) -> Vec<usize> {
        let Some(evidence) = &self.raw.evidence else {
            return Vec::new();
        };
        let mut coverage = [false; 64];
        let mut selected: Vec<(usize, usize)> = Vec::with_capacity(9);
        let mut count = 0;
        for entry in &self.eligible {
            let i = entry.original;
            let first = entry.first;
            if first == i {
                coverage[first] = entry.length < capacity && known(&self.raw.texts[i]);
            }
            if !coverage[first] {
                if i == 0 {
                    return Vec::new();
                }
                continue;
            }
            if let Some((_, previous)) = selected.iter_mut().find(|(key, _)| *key == first) {
                if f64::from_bits(evidence[i]) > f64::from_bits(evidence[*previous]) {
                    *previous = i;
                }
            } else {
                selected.push((first, i));
            }
            count += 1;
            if count == 9 {
                break;
            }
        }
        let mut indices: Vec<_> = selected.into_iter().map(|(_, i)| i).collect();
        indices.sort_unstable();
        indices
    }
}

pub(crate) fn decide(
    reranker: &mut Reranker,
    plan: &Prepared,
    cancel: &dyn Fn() -> bool,
) -> Result<Decision, Cancelled> {
    decide_with_context(reranker, plan, &plan.raw.context, cancel)
}

pub(crate) fn decide_with_context(
    reranker: &mut Reranker,
    plan: &Prepared,
    context: &str,
    cancel: &dyn Fn() -> bool,
) -> Result<Decision, Cancelled> {
    let request = &plan.raw;
    let covered = |text: &str| text.chars().all(|ch| reranker.model().token(ch).is_some());
    let capacity = reranker.model().context_length();
    if let Some(evidence) = &request.evidence {
        if !plan.has_choice() || evidence.len() != request.texts.len() {
            return Ok((None, 0.0));
        }
        let indices = plan.subset(capacity, covered);
        if indices.len() < 2 {
            // Same spelling, distinct objects (e.g. phrase and user_phrase).
            // The neural term cancels exactly. Preserve the winning source so
            // Rime can learn from the same object it used before deduplication.
            return Ok((indices.first().copied().filter(|&i| i != 0), 0.0));
        }
        let subset: Vec<&str> = indices.iter().map(|&i| request.texts[i].as_str()).collect();
        let priors: Vec<f64> = indices
            .iter()
            .map(|&i| f64::from_bits(evidence[i]))
            .collect();
        if priors.iter().any(|v| !v.is_finite()) {
            return Ok((None, 0.0));
        }
        let (best, margin) =
            reranker.rank_with_margin_cancellable(context, &subset, &priors, cancel)?;
        let i = indices[best.unwrap_or(0)];
        Ok(((i != 0).then_some(i), margin))
    } else {
        let texts: Vec<_> = request.texts.iter().map(String::as_str).collect();
        let facts: Vec<CandidateFacts> = texts
            .iter()
            .enumerate()
            .map(|(i, text)| CandidateFacts {
                answers_key: request.facts[i].0 && text.chars().count() < capacity && covered(text),
                trusted_dictionary_hit: request.facts[i].1,
            })
            .collect();
        reranker
            .best_where_cancellable(context, &texts, |i| facts[i], cancel)
            .map(|winner| (winner, 0.0))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn plan(texts: &[&str], priors: &[f64]) -> Plan {
        Request {
            context: String::new(),
            texts: texts.iter().map(|s| s.to_string()).collect(),
            facts: vec![(true, false); texts.len()],
            evidence: Some(priors.iter().map(|p| p.to_bits()).collect()),
            policy_key: String::new(),
        }
        .prepare()
    }
    #[test]
    fn strongest_duplicate_keeps_original_index_and_nine_eligible_slots() {
        let p = plan(
            &[
                "甲", "乙", "甲", "乙", "丙", "丁", "戊", "己", "庚", "辛", "壬",
            ],
            &[1., 2., 3., 2., 4., 5., 6., 7., 8., 9., 10.],
        );
        assert_eq!(p.subset(256, |_| true), [1, 2, 4, 5, 6, 7, 8]);
        assert_eq!(p.subset(256, |text| text != "丙"), [1, 2, 5, 6, 7, 8, 9]);
        assert!(p.subset(256, |text| text != "甲").is_empty());
        let duplicate = plan(&["甲", "甲"], &[1., 2.]);
        assert!(duplicate.has_choice());
        assert_eq!(duplicate.subset(256, |_| true), [1]);
        assert_eq!(plan(&["甲", "甲"], &[2., 2.]).subset(256, |_| true), [0]);
        assert!(duplicate.subset(256, |_| false).is_empty());
    }
    #[test]
    fn per_model_coverage_and_lengths_are_not_shared() {
        let p = plan(&["甲", "甲乙", "甲丙", "丁"], &[1., 2., 3., 4.]);
        assert_eq!(p.subset(2, |_| true), [0, 3]);
        assert_eq!(p.subset(32, |text| text != "丁"), [0, 1, 2]);
    }
}
