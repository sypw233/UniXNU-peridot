// SPDX-License-Identifier: MIT
//! In-flight source-use counts, separate from cached IOSurface mapping ownership.
use std::ffi::c_void;

pub type SurfaceUseFn = unsafe extern "C" fn(*const c_void);

#[derive(Clone, Copy)]
pub struct SurfaceUse {
    begin: SurfaceUseFn,
    end: SurfaceUseFn,
    context: usize,
}

impl SurfaceUse {
    /// # Safety
    /// The paired callbacks must be thread-safe. `context` must stay valid while
    /// the owner passed to `acquire` lives, including after a failed submission.
    pub unsafe fn new(
        begin: Option<SurfaceUseFn>,
        end: Option<SurfaceUseFn>,
        context: *const c_void,
    ) -> Result<Option<Self>, String> {
        match (begin, end) {
            (None, None) => Ok(None),
            (Some(begin), Some(end)) if !context.is_null() => {
                Ok(Some(Self { begin, end, context: context as usize }))
            }
            _ => Err("surface use requires paired callbacks and a non-null context".into()),
        }
    }

    pub fn acquire<T>(self, owner: T) -> SurfaceUseGuard<T> {
        // SAFETY: the constructor's contract; owner is already retained.
        unsafe { (self.begin)(self.context as *const c_void) };
        SurfaceUseGuard { callbacks: self, _owner: owner }
    }
}

/// Owns the source independently of the caller's texture and ends its use before
/// releasing the source. Drop runs both at completion and on every failure path.
pub struct SurfaceUseGuard<T> {
    callbacks: SurfaceUse,
    _owner: T,
}

impl<T> Drop for SurfaceUseGuard<T> {
    fn drop(&mut self) {
        // SAFETY: _owner is still alive throughout this Drop implementation.
        unsafe { (self.callbacks.end)(self.callbacks.context as *const c_void) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{Arc, atomic::{AtomicUsize, Ordering::SeqCst}};

    #[derive(Default)]
    struct Surface { uses: AtomicUsize, begins: AtomicUsize, ends: AtomicUsize }
    unsafe extern "C" fn begin(context: *const c_void) {
        let surface = unsafe { &*context.cast::<Surface>() };
        surface.begins.fetch_add(1, SeqCst);
        surface.uses.fetch_add(1, SeqCst);
    }
    unsafe extern "C" fn end(context: *const c_void) {
        let surface = unsafe { &*context.cast::<Surface>() };
        assert!(surface.uses.fetch_sub(1, SeqCst) > 0);
        surface.ends.fetch_add(1, SeqCst);
    }
    fn callbacks(surface: &Arc<Surface>) -> SurfaceUse {
        unsafe { SurfaceUse::new(Some(begin), Some(end), Arc::as_ptr(surface).cast()) }
            .unwrap().unwrap()
    }

    #[test]
    fn cached_source_recycles_for_ten_thousand_frames() {
        let cached = Arc::new(Surface::default());
        let callbacks = callbacks(&cached);
        for _ in 0..10_000 {
            assert_eq!(cached.uses.load(SeqCst), 0);
            let conversion = callbacks.acquire(cached.clone());
            assert_eq!(cached.uses.load(SeqCst), 1);
            drop(conversion);
            // The texture/import cache remains alive between frames.
            assert_eq!(Arc::strong_count(&cached), 1);
            assert_eq!(cached.uses.load(SeqCst), 0);
        }
        assert_eq!(cached.begins.load(SeqCst), 10_000);
        assert_eq!(cached.ends.load(SeqCst), 10_000);
    }

    #[test]
    fn overlapping_conversions_release_out_of_order_on_another_thread() {
        let surface = Arc::new(Surface::default());
        let callbacks = callbacks(&surface);
        let a = callbacks.acquire(surface.clone());
        let b = callbacks.acquire(surface.clone());
        let c = callbacks.acquire(surface.clone());
        assert_eq!(surface.uses.load(SeqCst), 3);
        std::thread::spawn(move || drop(b)).join().unwrap();
        assert_eq!(surface.uses.load(SeqCst), 2);
        drop(c);
        assert_eq!(surface.uses.load(SeqCst), 1);
        drop(a);
        assert_eq!(surface.uses.load(SeqCst), 0);
    }

    #[test]
    fn early_failure_and_rejected_completion_registration_balance_counts() {
        let surface = Arc::new(Surface::default());
        let callbacks = callbacks(&surface);
        let fail_encoding = || -> Result<(), ()> {
            let _source = callbacks.acquire(surface.clone());
            Err(())
        };
        assert!(fail_encoding().is_err());
        assert_eq!(surface.uses.load(SeqCst), 0);
        let source = callbacks.acquire(surface.clone());
        let handler: Box<dyn FnOnce() + Send> = Box::new(move || drop(source));
        // A failed add_completed_handler drops the closure without invoking it.
        drop(handler);
        assert_eq!(surface.uses.load(SeqCst), 0);
    }

    #[test]
    fn completion_keeps_source_alive_after_caller_drops_it() {
        let surface = Arc::new(Surface::default());
        let weak = Arc::downgrade(&surface);
        let in_flight = callbacks(&surface).acquire(surface.clone());
        drop(surface);
        assert_eq!(weak.upgrade().unwrap().uses.load(SeqCst), 1);
        drop(in_flight);
        assert!(weak.upgrade().is_none());
    }

    #[test]
    fn rejects_unbalanced_callbacks_without_incrementing() {
        let surface = Arc::new(Surface::default());
        let context = Arc::as_ptr(&surface).cast();
        assert!(unsafe { SurfaceUse::new(Some(begin), None, context) }.is_err());
        assert!(unsafe { SurfaceUse::new(None, Some(end), context) }.is_err());
        assert!(unsafe { SurfaceUse::new(Some(begin), Some(end), std::ptr::null()) }.is_err());
        assert!(unsafe { SurfaceUse::new(None, None, context) }.unwrap().is_none());
        assert_eq!(surface.begins.load(SeqCst), 0);
    }
}
