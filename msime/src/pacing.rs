//! Delay only replaceable desktop requests made while a spelling is changing
//! rapidly. The worker owns its deadline, so a final decision needs no new key.
use crate::session::QuickResult;
use std::time::{Duration, Instant};

#[derive(Default)]
pub(crate) struct Pace {
    previous: Option<(Instant, String, String)>,
    gap: Option<Duration>,
}

impl Pace {
    pub fn clear(&mut self) {
        self.previous = None;
        self.gap = None;
    }

    pub fn rapid(&mut self, now: Instant, code: &str, context: &str) -> bool {
        // Beyond this cadence an ordinary review will start before the next
        // key anyway. Let it run in parallel with the quick pass immediately.
        self.gap = self.previous.as_ref().and_then(|(last, old, prior)| {
            let gap = now.saturating_duration_since(*last);
            (!old.is_empty()
                && !code.is_empty()
                && old != code
                && context == prior
                && (old.starts_with(code) || code.starts_with(old))
                && gap <= Duration::from_millis(40))
            .then_some(gap)
        });
        self.previous = Some((now, code.to_owned(), context.to_owned()));
        self.gap.is_some()
    }

    pub fn review_delay(&self, quick: &QuickResult, short: bool) -> Duration {
        let (winner, status, _, margin) = quick;
        let Some(gap) = self.gap else {
            return Duration::ZERO;
        };
        // Only agreement with the original first candidate can wait. Require
        // stronger evidence for a longer wait or a more complex candidate pool.
        if !matches!(status.as_str(), "scored" | "cached")
            || winner.is_some()
            || !margin.is_finite()
            || *margin < 0.35
            || (gap > Duration::from_millis(15) && *margin < if short { 0.8 } else { 1.0 })
        {
            return Duration::ZERO;
        }
        // Deadlines are absolute from entry, including the synchronous pass.
        // A few ms of slack covers variation in the next key's translation.
        let ms = (gap.as_millis() as u64 + 6).clamp(12, 44);
        Duration::from_millis(ms)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn unrelated_requests_and_idle_keys_are_immediate() {
        let mut p = Pace::default();
        let t = Instant::now();
        assert!(!p.rapid(t, "ni", "上文"));
        assert!(p.rapid(t + Duration::from_millis(35), "nih", "上文"));
        assert!(!p.rapid(t + Duration::from_millis(50), "niha", "已变"));
        assert!(!p.rapid(t + Duration::from_millis(65), "xx", "已变"));
        assert!(!p.rapid(t + Duration::from_millis(180), "xxx", "已变"));
        assert!(!p.rapid(t + Duration::from_millis(225), "xxxx", "已变"));
        p.clear();
        assert!(!p.rapid(t + Duration::from_millis(230), "xx", "已变"));
    }
    #[test]
    fn delay_is_bounded_and_only_for_confident_agreement() {
        let delay = |ms, best, status: &str, margin, small| {
            let mut p = Pace::default();
            let t = Instant::now();
            p.rapid(t, "ni", "上文");
            p.rapid(t + Duration::from_millis(ms), "nih", "上文");
            p.review_delay(&(best, status.to_owned(), 0.5, margin), small)
                .as_millis()
        };
        assert_eq!(delay(40, None, "scored", 1.0, true), 44);
        assert_eq!(delay(35, None, "cached", 1.0, false), 41);
        assert_eq!(delay(35, None, "scored", 0.85, false), 0);
        assert_eq!(delay(35, None, "scored", 0.85, true), 41);
        assert_eq!(delay(10, None, "cached", 0.5, false), 16);
        assert_eq!(delay(3, None, "scored", 0.5, false), 12);
        assert_eq!(delay(5, None, "scored", 0.1, true), 0);
        assert_eq!(delay(8, None, "timeout", 1.0, true), 0);
        assert_eq!(delay(9, Some(1), "scored", 1.0, true), 0);
        assert_eq!(delay(41, None, "scored", 2.0, true), 0);
    }
}
