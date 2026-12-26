// Modified by p4x-charm (2026-12) for ESP32-P4; see docs/chibi-runtime-5108208.patch for the changes from chibi-runtime rev 5108208.
pub mod fastmath;
pub mod gguf;
pub mod integer;
pub mod linear;
pub mod memory;
pub mod npy;
pub mod ops;
pub mod weights;
pub mod wide;

/// 段階ごとの所要時間の記録（p4x-charm が足したもの）。`profile::take()` で読み出して消す。
pub mod profile {
    use std::sync::Mutex;
    use std::time::Instant;

    static TIMES: Mutex<Vec<(&'static str, u32)>> = Mutex::new(Vec::new());

    pub struct Span(&'static str, Instant);

    pub fn span(name: &'static str) -> Span {
        Span(name, Instant::now())
    }

    impl Drop for Span {
        fn drop(&mut self) {
            let ms = self.1.elapsed().as_micros() as u32;   // 短い区間が 0 にならないよう、マイクロ秒で貯める
            let mut times = TIMES.lock().unwrap();
            match times.iter_mut().find(|(n, _)| *n == self.0) {
                Some(entry) => entry.1 += ms,
                None => times.push((self.0, ms)),
            }
        }
    }

    pub fn take() -> String {
        std::mem::take(&mut *TIMES.lock().unwrap()).iter().map(|(n, us)| format!("{n}={}", us / 1000)).collect::<Vec<_>>().join(" ")
    }
}

/// 行ごとに独立な計算を 2 つのスレッドに分ける（p4x-charm が足したもの）。ESP32-P4 の 2 コアを使うためで、
/// 各行の計算は分けても同じ順序で行われるので、結果は 1 スレッドのときとビット単位で同じになる。
pub mod par {
    use std::sync::atomic::{AtomicBool, AtomicU8, Ordering};
    use std::sync::{Condvar, Mutex};

    static TWO: AtomicBool = AtomicBool::new(false);
    /// 分けた計算の最中か。その中でさらに分けると、2 コアに 3 本目のスレッドが乗るだけになる。
    static ACTIVE: AtomicBool = AtomicBool::new(false);
    /// これより少ない行はスレッドを起こすほうが高くつく
    const MIN_ROWS: usize = 16;
    const STACK: usize = 24 * 1024;

    pub fn set_two_threads(on: bool) {
        TWO.store(on, Ordering::Relaxed);
    }

    /// 行を分ける位置（4 の倍数。4 行ずつまとめて計算する箇所の区切りを変えないため）。分けないなら None。
    pub fn cut(rows: usize) -> Option<usize> {
        (TWO.load(Ordering::Relaxed) && !ACTIVE.load(Ordering::Relaxed) && rows >= MIN_ROWS).then(|| (rows / 2).next_multiple_of(4))
    }

    /// `second` を別スレッドで、`first` をこのスレッドで走らせ、両方の結果を返す。
    pub fn join<A, B: Send>(first: impl FnOnce() -> A, second: impl FnOnce() -> B + Send) -> (A, B) {
        if ACTIVE.swap(true, Ordering::Relaxed) {
            return (first(), second());
        }
        let result = spawn(first, second);
        ACTIVE.store(false, Ordering::Relaxed);
        result
    }

    /// 互いに独立な 2 つの計算を、2 スレッドが使えるなら並べて、使えないなら順に行う。
    pub fn both<A, B: Send>(first: impl FnOnce() -> A, second: impl FnOnce() -> B + Send) -> (A, B) {
        if TWO.load(Ordering::Relaxed) { join(first, second) } else { (first(), second()) }
    }

    /// 相方のスレッドに渡す仕事。呼び出し側は終わるまで待つので、借用は仕事の間ずっと生きている。
    struct Job(*mut (dyn FnMut() + Send));
    unsafe impl Send for Job {}

    struct Desk {
        job: Option<Job>,
        busy: bool,
    }

    static DESK: Mutex<Desk> = Mutex::new(Desk { job: None, busy: false });
    static POSTED: Condvar = Condvar::new();
    static DONE: Condvar = Condvar::new();
    /// 0: まだ起こしていない、1: 相方がいる、2: 起こせなかった（以後は 1 スレッドで計算する）
    static WORKER: AtomicU8 = AtomicU8::new(0);

    /// 相方のスレッドは一度だけ起こして使い回す。計算のたびに作ると、ESP32 ではスタックの確保にいずれ失敗する。
    fn worker() -> bool {
        if WORKER.load(Ordering::Relaxed) == 0 {
            let started = std::thread::Builder::new().stack_size(STACK).spawn(|| {
                loop {
                    let mut desk = DESK.lock().unwrap();
                    while desk.job.is_none() {
                        desk = POSTED.wait(desk).unwrap();
                    }
                    let job = desk.job.take().unwrap();
                    drop(desk);
                    unsafe { (*job.0)() };
                    DESK.lock().unwrap().busy = false;
                    DONE.notify_one();
                }
            });
            WORKER.store(if started.is_ok() { 1 } else { 2 }, Ordering::Relaxed);
        }
        WORKER.load(Ordering::Relaxed) == 1
    }

    fn spawn<A, B: Send>(first: impl FnOnce() -> A, second: impl FnOnce() -> B + Send) -> (A, B) {
        if !worker() {
            return (first(), second());
        }
        let mut result = None;
        let mut second = Some(second);
        let mut job = || result = Some((second.take().unwrap())());
        let erased: &mut (dyn FnMut() + Send) = &mut job;
        // 寿命を消して渡す。下で終わりを待つので、仕事が借りているものはそれまで生きている。
        let erased: *mut (dyn FnMut() + Send + 'static) = unsafe { std::mem::transmute(erased) };
        {
            let mut desk = DESK.lock().unwrap();
            desk.job = Some(Job(erased));
            desk.busy = true;
        }
        POSTED.notify_one();
        let a = first();
        let mut desk = DESK.lock().unwrap();
        while desk.busy {
            desk = DONE.wait(desk).unwrap();
        }
        drop(desk);
        (a, result.expect("the second half ran"))
    }
}
