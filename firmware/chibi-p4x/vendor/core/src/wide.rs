// Added by p4x-charm (2026-12) for ESP32-P4; not part of chibi-runtime. Apache-2.0.
//! p4x-charm が足したもの: 行列積を 16 ビット整数の内積で取る。ESP32-P4 の SIMD 命令 (PIE) は整数しか扱えず、
//! 浮動小数の積和は 1 つずつになるので、行ごとに ±1023 へ丸めてから 8 要素ずつ掛けて足す。
//!
//! 丸めるので結果は浮動小数の計算と同じビットにはならない（1 行の最大値の 1/1023 刻み）。Q4_1 の重みは元が
//! 4 ビットなので、出力ごとに ±1023 へ直しても失うものはほぼ無い。入力は、元の整数積がブロックごとに 8 ビットへ
//! 丸めていたのを、行ごとに 11 ビットへ丸める形に変わる。
use std::sync::atomic::{AtomicBool, Ordering};

/// この計算を使うか。ESP32-P4 では既定で使う。他の CPU では音の照合のために切り替えられる。
pub static FAST: AtomicBool = AtomicBool::new(cfg!(target_arch = "riscv32"));

const TOP: f32 = 1023.0;
/// 内積の長さの上限: 1023² × 2000 < 2³¹ なので、和は 32 ビットに収まる。
const MAX_LEN: usize = 2000;
/// 一度に丸めておく重みの量（16 ビット値の個数）。1 次キャッシュに収まる 16 KB。
const TILE: usize = 8192;

pub fn enabled(inputs: usize) -> bool {
    FAST.load(Ordering::Relaxed) && inputs <= MAX_LEN
}

#[cfg(target_arch = "riscv32")]
unsafe extern "C" {
    /// asm/p4_dots.S。out[k] = x と w の k 行目（8·vecs 要素ずつ）の内積。x, w は 16 バイト境界にあること。
    fn p4_dots_s16(x: *const i16, w: *const i16, out: *mut i32, count: i32, vecs: i32);
}

/// 16 バイト境界から始まる 16 ビット値の列（PIE のロードは境界にないと黙って手前から読む）。
struct Words {
    store: Vec<i16>,
    skip: usize,
    len: usize,
}

impl Words {
    fn new(len: usize) -> Self {
        let store = vec![0i16; len + 8];
        let skip = store.as_ptr().cast::<u8>().align_offset(16) / 2;
        Words { store, skip, len }
    }

    fn all(&self) -> &[i16] {
        &self.store[self.skip..self.skip + self.len]
    }

    fn all_mut(&mut self) -> &mut [i16] {
        &mut self.store[self.skip..self.skip + self.len]
    }
}

/// row を ±1023 に丸めて out の先頭に置き（残りは 0 のまま）、1 目盛りの大きさを返す。
fn quantize(row: &[f32], out: &mut [i16]) -> f32 {
    let top = row.iter().fold(0f32, |m, v| m.max(v.abs()));
    if !(top > 0.0 && top.is_finite()) {
        out[..row.len()].fill(0);
        return 0.0;
    }
    let inverse = TOP / top;
    for (o, v) in out.iter_mut().zip(row) {
        let t = v * inverse;
        *o = (t + 0.5f32.copysign(t)) as i32 as i16;
    }
    top / TOP
}

/// out[k] = x と、w の k 行目（m 要素ずつ）の内積。
fn dots(x: &[i16], w: &[i16], out: &mut [i32], m: usize) {
    assert!(x.len() >= m && w.len() >= out.len() * m && m % 8 == 0 && !out.is_empty());
    #[cfg(target_arch = "riscv32")]
    if crate::integer::PIE.load(Ordering::Relaxed) {
        unsafe { p4_dots_s16(x.as_ptr(), w.as_ptr(), out.as_mut_ptr(), out.len() as i32, (m / 8) as i32) };
        return;
    }
    for (k, o) in out.iter_mut().enumerate() {
        let mut sum = 0i32;
        for (a, b) in x[..m].iter().zip(&w[k * m..(k + 1) * m]) {
            sum += i32::from(*a) * i32::from(*b);
        }
        *o = sum;
    }
}

/// ±1023 に丸めた重み [outputs, m]（m は 8 の倍数に切り上げた入力数）と、出力ごとの 1 目盛りの大きさ。
pub struct Rounded {
    values: Words,
    scales: Vec<f32>,
}

impl Rounded {
    /// `fill(o, line)` が出力 o の重み n 個を line に書く。
    pub fn new(n: usize, outputs: usize, fill: impl Fn(usize, &mut [f32])) -> Self {
        let m = n.next_multiple_of(8);
        let mut values = Words::new(outputs * m);
        let (mut scales, mut line) = (vec![0f32; outputs], vec![0f32; n]);
        for o in 0..outputs {
            fill(o, &mut line);
            scales[o] = quantize(&line, &mut values.all_mut()[o * m..(o + 1) * m]);
        }
        Rounded { values, scales }
    }
}

/// 丸めた重みの置き場。モデルの重みは実行中ずっと同じ場所にあるので、その番地で引く。毎回丸め直すと、行列積の時間の
/// 4 分の 1 がそれに消えた（実機計測 2026-12-26）。全部で重み 1 個あたり 2 バイト（chibi-tts で約 9 MB）を使う。
static KEEP_BYTES: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(16 << 20);

/// 取っておく量の上限を変える。空きメモリの少ない本番では、合成中の作業領域が足りなくならない量にする。
pub fn set_keep_bytes(bytes: usize) {
    KEEP_BYTES.store(bytes, std::sync::atomic::Ordering::Relaxed);
}
static KEPT: std::sync::Mutex<Vec<(usize, std::sync::Arc<Rounded>)>> = std::sync::Mutex::new(Vec::new());

/// 番地 key の重みを丸めたもの。無ければ build で作って取っておく。
pub fn kept(key: usize, build: impl FnOnce() -> Rounded) -> std::sync::Arc<Rounded> {
    let mut all = KEPT.lock().unwrap();
    if let Some((_, found)) = all.iter().find(|(k, _)| *k == key) {
        return found.clone();
    }
    let made = std::sync::Arc::new(build());
    // 取っておくのは KEEP_BYTES まで。超えたぶんは使うたびに作り直す（遅くなるだけで結果は同じ）
    let held: usize = all.iter().map(|(_, r)| r.values.len * 2).sum();
    if held + made.values.len * 2 <= KEEP_BYTES.load(std::sync::atomic::Ordering::Relaxed) {
        all.push((key, made.clone()));
    }
    made
}

/// y[rows, outputs] += x[rows, n] · wᵀ。
pub fn rows_into(x: &[f32], rows: usize, n: usize, outputs: usize, w: &Rounded, y: &mut [f32]) {
    assert!(x.len() >= rows * n && y.len() >= rows * outputs && n <= MAX_LEN);
    let m = n.next_multiple_of(8);
    assert!(w.values.len == outputs * m && w.scales.len() == outputs);
    let span = crate::profile::span("w.x");
    let mut xi = Words::new(rows * m);
    let mut xs = vec![0f32; rows];
    for row in 0..rows {
        xs[row] = quantize(&x[row * n..(row + 1) * n], &mut xi.all_mut()[row * m..(row + 1) * m]);
    }
    drop(span);
    let _dots = crate::profile::span("w.dots");
    let group = (TILE / m).clamp(1, outputs);
    let mut sums = vec![0i32; group];
    for first in (0..outputs).step_by(group) {
        let count = (outputs - first).min(group);
        let (wi, ws) = (&w.values.all()[first * m..(first + count) * m], &w.scales[first..first + count]);
        for row in 0..rows {
            dots(&xi.all()[row * m..(row + 1) * m], wi, &mut sums[..count], m);
            let scale = xs[row];
            for (k, yv) in y[row * outputs + first..row * outputs + first + count].iter_mut().enumerate() {
                *yv += scale * ws[k] * sums[k] as f32;
            }
        }
    }
}

/// これより小さい重みは 0 にする: exp(-12) ≈ 6e-6 で、±1023 に丸めると最大の重みの 1/2046 未満は 0 になる。
const FAINT: f32 = -12.0;

/// row を exp((row - 最大) · scale) に書き換え、その合計を返す（softmax の分子と分母）。
fn weights(row: &mut [f32], scale: f32) -> f32 {
    let top = row.iter().copied().fold(f32::NEG_INFINITY, f32::max);
    let mut total = 0.0;
    for v in row.iter_mut() {
        let x = (*v - top) * scale;
        *v = if x > FAINT {
            // exp(x) = 2ⁿ · exp(r)。n は四捨五入（x <= 0 なので -0.5 して切り捨て）、|r| <= ln2 / 2
            let n = (x * std::f32::consts::LOG2_E - 0.5) as i32;
            let r = x - n as f32 * std::f32::consts::LN_2;
            let p = 1.0 + r * (1.0 + r * (0.5 + r * (0.166_666_67 + r * (0.041_666_42 + r * 0.008_333_45))));
            p * f32::from_bits(((n + 127) as u32) << 23)
        } else {
            0.0
        };
        total += *v;
    }
    total
}

/// 注意機構の 1 ヘッド: out[rows, width] = softmax(q · kᵀ · scale) · v。q, k, v は [rows, width]。
///
/// rows × rows の表は作らず、1 行ずつ「スコア → softmax → v との積」まで済ませる。表は数百 KB になり、ESP32-P4 では
/// PSRAM との間を何度も行き来して、計算より転送に時間がかかっていた（実機計測 2026-12-26）。
pub fn attention_head(q: &[f32], k: &[f32], v: &[f32], rows: usize, width: usize, scale: f32, out: &mut [f32]) {
    assert!(q.len() >= rows * width && k.len() >= rows * width && v.len() >= rows * width && out.len() >= rows * width);
    assert!(rows <= MAX_LEN && width <= MAX_LEN);
    let (m, long) = (width.next_multiple_of(8), rows.next_multiple_of(8));
    let span = crate::profile::span("h.setup");
    let mut ki = Words::new(rows * m);
    let mut ks = vec![0f32; rows];
    for s in 0..rows {
        ks[s] = quantize(&k[s * width..(s + 1) * width], &mut ki.all_mut()[s * m..(s + 1) * m]);
    }
    // v は列ごと（出力の要素ごと）に並べ直して丸める
    let mut vi = Words::new(width * long);
    let (mut vs, mut line) = (vec![0f32; width], vec![0f32; rows]);
    for j in 0..width {
        for s in 0..rows {
            line[s] = v[s * width + j];
        }
        vs[j] = quantize(&line, &mut vi.all_mut()[j * long..(j + 1) * long]);
    }
    drop(span);
    let (ki, vi, ks, vs) = (&ki, &vi, &ks, &vs);
    let work = |q: &[f32], out: &mut [f32]| {
        let (mut qi, mut pi) = (Words::new(m), Words::new(long));
        let (mut sums, mut row, mut mixed) = (vec![0i32; rows], vec![0f32; rows], vec![0i32; width]);
        for (qr, or) in q.chunks_exact(width).zip(out.chunks_exact_mut(width)) {
            let span = crate::profile::span("h.scores");
            let qs = quantize(qr, qi.all_mut());
            dots(qi.all(), ki.all(), &mut sums, m);
            for s in 0..rows {
                row[s] = qs * ks[s] * sums[s] as f32;
            }
            drop(span);
            let span = crate::profile::span("h.exp");
            let total = weights(&mut row, scale);
            drop(span);
            let span = crate::profile::span("h.round");
            let ps = quantize(&row, pi.all_mut()) / total;
            drop(span);
            let _mix = crate::profile::span("h.mix");
            dots(pi.all(), vi.all(), &mut mixed, long);
            for j in 0..width {
                or[j] = ps * vs[j] * mixed[j] as f32;
            }
        }
    };
    match crate::par::cut(rows) {
        Some(cut) => {
            let (qa, qb) = q[..rows * width].split_at(cut * width);
            let (oa, ob) = out[..rows * width].split_at_mut(cut * width);
            crate::par::join(|| work(qa, oa), || work(qb, ob));
        }
        None => work(&q[..rows * width], &mut out[..rows * width]),
    }
}
