//! chibi-tts を端末の中で動かすための薄い包み。
//!
//! chibi-runtime の JS 側 (js/tts.mjs, js/frontend.js) がやっている「文に切る → chibi-yomi で読む →
//! モデルの入力に直す（無声化の規則 devoice-v2）→ 1 文ずつ合成」を Rust に移し、C から呼べるようにしている。
use std::collections::{HashMap, HashSet, VecDeque};

use chibi_core::gguf;
use chibi_tts::model::{Model as Voice, Options};
use chibi_yomi::model::Model as Yomi;
use chibi_yomi::words::Words;
use unicode_normalization::UnicodeNormalization;

mod ffi;
pub mod text;

const UNK: &str = "<unk>";
const SPECIALS: [&str; 8] = ["<pad>", "<bos>", "<eos>", "<sp>", "<unk>", "_", "?", "!"];
const PEAK: f32 = 0.99;
/// js/tts.mjs と同じく、max_tokens からこれだけ余らせる
const TOKEN_MARGIN: usize = 12;

pub struct Utterance {
    pub ids: Vec<usize>,
    pub stress: Vec<usize>,
}

pub struct Speaker {
    voice: Voice<'static>,
    yomi: Yomi<'static>,
    words: Words,
    ids: HashMap<String, usize>,
    phones: HashSet<String>,
}

impl Speaker {
    /// `tts` と `yomi` は GGUF ファイルの中身（4 バイト境界に置かれ、ずっと生きていること）。`words` は words.tsv。
    pub fn new(tts: &'static [u8], yomi: &'static [u8], words: &str) -> Result<Self, String> {
        let voice = Voice::new(&gguf::read(tts)?)?;
        let yomi = Yomi::new(&gguf::read(yomi)?)?;
        let words = if words.is_empty() { Words::default() } else { Words::parse(&nfkc(words))? };
        let symbols = &voice.config.symbols;
        let ids = symbols.iter().enumerate().map(|(i, s)| (s.clone(), i)).collect();
        let phones = symbols.iter().filter(|s| !SPECIALS.contains(&s.as_str())).cloned().collect();
        Ok(Speaker { voice, yomi, words, ids, phones })
    }

    pub fn sample_rate(&self) -> u32 {
        self.voice.config.sample_rate as u32
    }

    pub fn voices(&self) -> &[String] {
        &self.voice.config.voices
    }

    /// 1 文ぶんの発話。読むものが無ければ空、長すぎれば読点などで切って複数になる。
    pub fn utterances(&self, sentence: &str) -> Result<Vec<Utterance>, String> {
        let sentence_nfkc = nfkc(sentence);
        let (read_text, spans) = self.words.find(sentence_nfkc.trim(), &Words::default());
        let Ok(out) = self.yomi.read(&read_text, &spans) else { return self.pieces(sentence) };
        let Ok(layer) = chibi_yomi::layer1::layer1(&read_text, &out.tokens, &out.long) else { return Ok(Vec::new()) };
        if layer.symbols.is_empty() {
            return Ok(Vec::new());
        }
        let named: Vec<String> = layer.symbols.iter().map(|s| if self.ids.contains_key(s) { s.clone() } else { UNK.into() }).collect();
        if !named.iter().any(|s| self.phones.contains(s) || s == UNK) {
            return Ok(Vec::new());
        }
        let pitch: Vec<usize> = layer.pitch.iter().map(|&p| p as usize).collect();
        let stress: Vec<usize> = if self.voice.config.pitch_values == 4 { pitch.clone() }
                                 else { pitch.iter().map(|&p| if p == text::FALL { text::HIGH } else { p }).collect() };
        let spoken = text::devoice(&named, &pitch, &self.phones);
        if spoken.len() > self.voice.config.max_tokens - TOKEN_MARGIN {
            return self.pieces(sentence);
        }
        Ok(vec![Utterance { ids: spoken.iter().map(|s| self.ids[s]).collect(), stress }])
    }

    fn pieces(&self, sentence: &str) -> Result<Vec<Utterance>, String> {
        let parts = text::shorter(sentence);
        if parts.is_empty() {
            return Err(format!("too long to speak, and too short to split: {sentence}"));
        }
        let mut out = Vec::new();
        for part in parts {
            out.extend(self.utterances(&part)?);
        }
        Ok(out)
    }

    /// 1 発話の音声 (-1..1)。大きすぎるときは全体を下げる。
    pub fn synthesize(&self, u: &Utterance, voice: usize, speed: f32, seed: u32) -> Result<Vec<f32>, String> {
        if voice >= self.voices().len() {
            return Err(format!("no voice {voice}"));
        }
        let options = Options { voice, speed, pitch_shift: 0.0, pitch_range: 1.0, seed };
        let mut audio = self.voice.synthesize::<String>(&u.ids, &u.stress, &options, None, None, Ok)?.audio;
        let loudest = audio.iter().fold(0f32, |m, v| m.max(v.abs()));
        if loudest > PEAK {
            audio.iter_mut().for_each(|v| *v *= PEAK / loudest);
        }
        Ok(audio)
    }

    /// 文章全体を文に切って並べる。
    pub fn queue(&self, text: &str) -> VecDeque<String> {
        text::sentences(&text::finished(text)).into()
    }
}

fn nfkc(text: &str) -> String {
    text.nfkc().collect()
}
