//! chibi-runtime の js/frontend.js（= chibi_tts.text / chibi_tts.speak）からの移植。元と同じ振る舞いに保つこと。
use std::collections::HashSet;

pub const HIGH: usize = 2;
pub const FALL: usize = 3;
const SP: &str = "<sp>";
const EOS: &str = "<eos>";
const PUNCTUATION: [&str; 3] = ["_", "?", "!"];
const MORA_END: [&str; 12] = ["a", "i", "u", "e", "o", "A", "I", "U", "E", "O", "N", "cl"];
const VOICELESS_ONSETS: [&str; 15] = ["k", "s", "t", "h", "p", "f", "sh", "ch", "ts", "ky", "hy", "py", "fy", "ty", "kw"];
const FRICATIVES: [&str; 6] = ["s", "sh", "h", "f", "hy", "fy"];
const FINAL: [&str; 4] = ["_", "?", "!", EOS];

struct Mora {
    onset: Vec<String>,
    end: usize,
    pitch: usize,
    after: String,
}

/// 規則 devoice-v2: 無声子音にはさまれた i / u などを無声化（大文字）する。
pub fn devoice(symbols: &[String], stress: &[usize], phones: &HashSet<String>) -> Vec<String> {
    let mut morae: Vec<Mora> = Vec::new();
    let mut onset: Vec<String> = Vec::new();
    for (i, s) in symbols.iter().enumerate() {
        let s = s.as_str();
        if s == SP || s == EOS || PUNCTUATION.contains(&s) {
            if let Some(last) = morae.last_mut() {
                if last.after.is_empty() || last.after == SP {
                    last.after = s.to_string();
                }
            }
            continue;
        }
        if MORA_END.contains(&s) {
            morae.push(Mora { onset: std::mem::take(&mut onset), end: i, pitch: stress[i], after: String::new() });
        } else if phones.contains(s) {
            onset.push(s.to_string());
        }
    }
    let mut out = symbols.to_vec();
    let mut done = vec![false; morae.len()];
    let candidate = |m: &Mora| (symbols[m.end] == "i" || symbols[m.end] == "u")
        && m.onset.last().is_some_and(|o| VOICELESS_ONSETS.contains(&o.as_str()));
    let can_go = |k: usize| {
        let m = &morae[k];
        if FINAL.contains(&m.after.as_str()) || k + 1 == morae.len() {
            return m.onset.last().is_some_and(|o| o == "s") && symbols[m.end] == "u";
        }
        let next = &morae[k + 1];
        m.pitch != FALL && symbols[next.end] != "cl" && next.onset.first().is_some_and(|o| VOICELESS_ONSETS.contains(&o.as_str()))
    };
    let mut k = 0;
    while k < morae.len() {
        if !candidate(&morae[k]) || (k > 0 && done[k - 1]) || !can_go(k) {
            k += 1;
            continue;
        }
        if k + 1 < morae.len() {
            let next = &morae[k + 1];
            if !FINAL.contains(&morae[k].after.as_str()) && next.onset.first().is_some_and(|o| FRICATIVES.contains(&o.as_str()))
                && candidate(next) && can_go(k + 1) {
                done[k + 1] = true;
                k += 2;
                continue;
            }
        }
        done[k] = true;
        k += 1;
    }
    for (j, m) in morae.iter().enumerate() {
        if done[j] {
            out[m.end] = out[m.end].to_uppercase();
        }
    }
    out
}

const ENDS: &str = "。．！？!?…";
const OPENING: &str = "「『（(【〈《“‘";
const CLOSING: &str = "」』）)】〉》\"'”’";

fn is_space(c: char) -> bool {
    c.is_whitespace() || c == '\u{feff}'
}

fn has_word(s: &str) -> bool {
    s.chars().any(|c| c.is_alphanumeric())
}

/// 。！？（括弧の外）と改行で文に切る。閉じ括弧や続く記号は前の文に付ける。
pub fn sentences(text: &str) -> Vec<String> {
    let mut parts: Vec<String> = Vec::new();
    for line in text.split(['\r', '\n']) {
        let mut squashed = String::new();
        let mut gap = false;
        for c in line.chars() {
            if is_space(c) { gap = true; continue; }
            if gap && !squashed.is_empty() { squashed.push(' '); }
            gap = false;
            squashed.push(c);
        }
        let chars: Vec<char> = squashed.chars().collect();
        let (mut current, mut depth, mut ended) = (String::new(), 0usize, false);
        for (i, &c) in chars.iter().enumerate() {
            if ended && (CLOSING.contains(c) || ENDS.contains(c)) {
                parts.last_mut().unwrap().push(c);
                continue;
            }
            ended = false;
            current.push(c);
            let decimal = c == '．' && i > 0 && i + 1 < chars.len() && chars[i - 1].is_numeric() && chars[i + 1].is_numeric();
            if OPENING.contains(c) {
                depth += 1;
            } else if CLOSING.contains(c) && depth > 0 {
                depth -= 1;
            } else if ENDS.contains(c) && depth == 0 && !decimal {
                parts.push(std::mem::take(&mut current));
                ended = true;
            }
        }
        if !current.trim().is_empty() {
            parts.push(current);
        }
    }
    let mut merged: Vec<String> = Vec::new();
    for part in parts {
        if !merged.is_empty() && !has_word(&part) {
            merged.last_mut().unwrap().push_str(&part);
        } else {
            merged.push(part);
        }
    }
    merged.into_iter().filter(|p| has_word(p)).map(|p| p.trim().to_string()).collect()
}

/// 文末の記号が無ければ 。 を足す。
pub fn finished(text: &str) -> String {
    let body = text.trim_end_matches(is_space);
    if body.is_empty() {
        return text.to_string();
    }
    let last = body.trim_end_matches(|c| CLOSING.contains(c)).chars().last();
    match last {
        Some(c) if ENDS.contains(c) || "、，,".contains(c) => text.to_string(),
        _ => format!("{body}。"),
    }
}

/// 長すぎる文を短く切る: 読点などの後ろで、だめなら文字数で半分に。
pub fn shorter(text: &str) -> Vec<String> {
    let mut pieces: Vec<String> = Vec::new();
    let mut current = String::new();
    for c in text.chars() {
        current.push(c);
        if "、，,；;：:".contains(c) {
            pieces.push(std::mem::take(&mut current));
        }
    }
    if !current.is_empty() {
        pieces.push(current);
    }
    if pieces.len() > 1 {
        return pieces;
    }
    let chars: Vec<char> = text.chars().collect();
    if chars.len() < 2 {
        return Vec::new();
    }
    let half = chars.len().div_ceil(2);
    vec![chars[..half].iter().collect(), chars[half..].iter().collect()]
}
