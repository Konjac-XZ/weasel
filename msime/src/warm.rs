//! One coalescing prefill slot per model. This is serviced by that model's
//! existing worker, never a third inference thread.
use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc,
};

#[derive(Default)]
pub(crate) struct Prefetch {
    pub reset: bool,
    queued: Option<Arc<str>>,
    current: Option<Arc<PrefixWork>>,
    pub started: u64,
    pub completed: u64,
    pub interrupted: u64,
    pub joined: u64,
}

pub(crate) struct PrefixWork {
    pub text: Arc<str>,
    obsolete: AtomicBool,
}

impl PrefixWork {
    pub fn cancelled(&self) -> bool {
        self.obsolete.load(Ordering::Acquire)
    }
}

impl Prefetch {
    pub fn pending(&self) -> bool {
        self.reset || self.queued.is_some()
    }

    pub fn clear(&mut self) {
        self.queued = None;
        if let Some(work) = &self.current {
            work.obsolete.store(true, Ordering::Release);
        }
        self.reset = true;
    }

    pub fn schedule(&mut self, text: Arc<str>) {
        if let Some(work) = &self.current {
            if work.text == text && !work.cancelled() {
                return;
            }
            work.obsolete.store(true, Ordering::Release);
        }
        self.queued = Some(text);
    }

    // A matching prefix belongs to the entire spelling, not the current
    // candidate job. Keep it even if the first key beats the worker to the
    // queue. Replacing individual keys must not restart that shared work.
    pub fn foreground(&mut self, context: &str) {
        if self.queued.as_deref() == Some(context) {
            self.joined += 1;
        } else {
            self.queued = None;
        }
        if let Some(work) = &self.current {
            if work.text.as_ref() == context && !work.cancelled() {
                self.joined += 1;
            } else {
                work.obsolete.store(true, Ordering::Release);
            }
        }
    }

    pub fn take(&mut self) -> Option<Arc<PrefixWork>> {
        let text = self.queued.take()?;
        let work = Arc::new(PrefixWork {
            text,
            obsolete: AtomicBool::new(false),
        });
        self.current = Some(work.clone());
        self.started += 1;
        Some(work)
    }

    pub fn finish(&mut self, success: bool) {
        let Some(work) = self.current.take() else {
            return;
        };
        if success && !work.cancelled() {
            self.completed += 1
        } else {
            self.interrupted += 1
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn rapid_keys_keep_queued_prefix_until_the_context_changes() {
        let mut s = Prefetch::default();
        s.schedule("共同上文".into());
        s.foreground("共同上文");
        s.foreground("共同上文");
        let work = s.take().expect("pending prefix survived the first keys");
        assert_eq!(&*work.text, "共同上文");
        s.schedule("后来".into());
        s.foreground("不同文档");
        assert!(work.cancelled());
        assert!(s.take().is_none());
        assert_eq!(s.joined, 2);
    }
    #[test]
    fn only_matching_work_survives_a_key_and_reset_drops_both_slots() {
        let mut s = Prefetch::default();
        s.schedule("一".into());
        s.schedule("二".into());
        let b = s.take().unwrap();
        assert_eq!(b.text.as_ref(), "二");
        s.foreground("二");
        assert!(!b.cancelled());
        s.foreground("三");
        assert!(b.cancelled());
        s.schedule("四".into());
        s.finish(false);
        let d = s.take().unwrap();
        s.schedule("五".into());
        s.clear();
        assert!(d.cancelled() && s.reset && s.take().is_none());
        assert_eq!((s.started, s.interrupted, s.joined), (2, 1, 1));
    }
}
