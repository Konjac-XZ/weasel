//! Per-session wakeup for a single waiter. The event is auto-reset, so a
//! reply or queue change between unlocking and entering the wait is not lost.
//! The caller always checks its own sequence and absolute deadline on wake.
#[cfg(windows)]
mod windows {
    use std::ffi::c_void;
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle, RawHandle};
    use std::ptr::null;
    use std::time::Duration;

    #[link(name = "kernel32")]
    extern "system" {
        fn CreateEventW(
            attrs: *const c_void,
            manual: i32,
            initial: i32,
            name: *const u16,
        ) -> RawHandle;
        fn SetEvent(event: RawHandle) -> i32;
        fn CreateWaitableTimerExW(
            attrs: *const c_void,
            name: *const u16,
            flags: u32,
            access: u32,
        ) -> RawHandle;
        fn SetWaitableTimer(
            timer: RawHandle,
            due: *const i64,
            period: i32,
            routine: *const c_void,
            argument: *const c_void,
            resume: i32,
        ) -> i32;
        fn CancelWaitableTimer(timer: RawHandle) -> i32;
        fn WaitForMultipleObjects(
            count: u32,
            handles: *const RawHandle,
            all: i32,
            milliseconds: u32,
        ) -> u32;
    }

    pub struct Wake {
        event: OwnedHandle,
        timer: OwnedHandle,
    }

    impl Wake {
        pub fn new() -> Option<Self> {
            const HIGH_RESOLUTION: u32 = 2;
            const SYNCHRONIZE_MODIFY_STATE: u32 = 0x00100002;
            // Both functions return NULL on failure and otherwise transfer
            // one handle to us. No handles leave this module.
            unsafe {
                let timer = CreateWaitableTimerExW(
                    null(),
                    null(),
                    HIGH_RESOLUTION,
                    SYNCHRONIZE_MODIFY_STATE,
                );
                if timer.is_null() {
                    return None;
                }
                let timer = OwnedHandle::from_raw_handle(timer);
                let event = CreateEventW(null(), 0, 0, null());
                if event.is_null() {
                    return None;
                }
                Some(Self {
                    event: OwnedHandle::from_raw_handle(event),
                    timer,
                })
            }
        }

        pub fn signal(&self) {
            // Even a failed signal is bounded by the independent deadline.
            unsafe {
                SetEvent(self.event.as_raw_handle());
            }
        }

        pub fn wait(&self, remaining: Duration) -> bool {
            // A negative value specifies a relative due time in 100 ns units.
            let due = -(remaining.as_nanos().div_ceil(100).max(1) as i64);
            let timer = self.timer.as_raw_handle();
            let handles = [self.event.as_raw_handle(), timer];
            unsafe {
                if SetWaitableTimer(timer, &due, 0, null(), null(), 0) == 0 {
                    return false;
                }
                let result = WaitForMultipleObjects(2, handles.as_ptr(), 0, u32::MAX);
                if result != 1 {
                    CancelWaitableTimer(timer);
                }
                matches!(result, 0 | 1)
            }
        }
    }
}

#[derive(Default)]
pub struct ReplySignal {
    cv: std::sync::Condvar,
    #[cfg(windows)]
    wake: Option<windows::Wake>,
}

impl ReplySignal {
    pub fn new() -> Self {
        Self {
            cv: std::sync::Condvar::new(),
            #[cfg(windows)]
            wake: windows::Wake::new(),
        }
    }

    pub fn notify(&self) {
        #[cfg(windows)]
        if let Some(wake) = &self.wake {
            wake.signal();
        }
        self.cv.notify_one();
    }

    // An idle review worker has no deadline. Sleep on the condition
    // variable until a publisher changes the queue under this same lock.
    #[cfg(windows)]
    pub fn wait_idle<'a, T>(
        &self,
        guard: std::sync::MutexGuard<'a, T>,
    ) -> std::sync::MutexGuard<'a, T> {
        self.cv.wait(guard).unwrap()
    }

    pub fn wait<T>(
        &self,
        state: &std::sync::Mutex<T>,
        deadline: std::time::Instant,
        pending: impl Fn(&T) -> bool,
    ) {
        #[cfg(windows)]
        if let Some(wake) = &self.wake {
            if wake.wait(deadline.saturating_duration_since(std::time::Instant::now())) {
                return;
            }
        }
        // Non-Windows systems and failed Windows handle/timer operations.
        // Check the predicate under the publisher's lock, including when
        // notification preceded the transition to this fallback.
        let guard = state.lock().unwrap();
        if let Some(remaining) = deadline.checked_duration_since(std::time::Instant::now()) {
            drop(
                self.cv
                    .wait_timeout_while(guard, remaining, |s| pending(s))
                    .unwrap(),
            );
        }
    }
}
