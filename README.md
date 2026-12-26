# P4X Charm

M5Stack CoreP4X を、**Claude Duet** と **ChatGPT Dots** に声で話しかけるためのキーチェーン端末にするプロジェクトです。
ボタンを押して話すと、返事が画面に出て、声で読み上げられます。読み上げの声は端末の中（ESP32-P4）で作れます。

<p>
  <img src="docs/images/screen-idle.png" width="240" alt="待機中の画面">
  <img src="docs/images/screen-listen.png" width="240" alt="話している間の画面">
  <img src="docs/images/screen-speak.png" width="240" alt="返事を読み上げている画面">
</p>

画像はすべて、実機の画面の中身をそのまま取り出したものです（文面は説明用の例）。

> [!NOTE]
> 個人で作っている非公式のものです。Duet にも Dots にも公開 API が無いため、Mac 上の専用 Chrome で Web 版の画面を操作しています。
> 画面のつくりが変わると動かなくなります。各サービスの利用規約は自分で確かめたうえで、自分の責任で使ってください。

## しくみ

```mermaid
flowchart LR
  A["CoreP4X<br>マイク・画面・スピーカー<br>読み上げの声を作る"] -- "Wi-Fi（WebSocket）" --> B["Mac のブリッジ<br>音声認識（Whisper）"]
  B -- "画面を操作（CDP）" --> C["専用 Chrome<br>claude.ai/duet<br>chatgpt.com"]
```

- 端末だけでは動きません。同じ Wi-Fi にいる Mac でブリッジを動かしておく必要があります
- API キーは使いません。専用 Chrome に自分でログインしておきます

## できること

| 画面 | 操作 | 動き |
|---|---|---|
| <img src="docs/images/screen-listen.png" width="160" alt=""> | 「話す」を押している間 | 録音し、指を離すと送信。短くタップすると、もう一度押すまで録音を続けます。**1 回 60 秒まで**（60 秒で自動的に送信） |
| <img src="docs/images/screen-think.png" width="160" alt=""> | 送信したあと | 聞き取った文が出て、返事を待ちます。「止める」で中断 |
| <img src="docs/images/screen-speak.png" width="160" alt=""> | 返事が届いたとき | 画面に出して読み上げます。顔や文面をタップすると全文表示 |
| <img src="docs/images/screen-memo.png" width="160" alt=""> | 「メモ」 | 長い録音（最長 60 分）。終えると文字起こしを Mac に保存し、エージェントにまとめを頼みます |
| <img src="docs/images/screen-preset.png" width="160" alt=""> | 「返信」 | 定型文を送ります。音量と、声を作る場所（本体 / Mac）もここで変えます |
| <img src="docs/images/screen-notify.png" width="160" alt=""> | エージェントから新着 | チャイムが鳴り、お知らせが出ます |

上のバーをタップするか、顔を左右にフリックすると、Duet と Dots を切り替えます。

## 必要なもの

- M5Stack CoreP4X と Stamp-AddOn C6 For P4（Wi-Fi 用。2.4GHz のみ）
- Apple シリコンの Mac（音声認識に mlx-whisper を使います）と Google Chrome
- arduino-cli、M5Stack Board Manager 3.3.10 以降、M5Unified / M5GFX 0.3.1 以降、WebSockets (Links2004)、ArduinoJson 7
- 持ち歩くなら 3.7V バッテリー

## 使いはじめる

### 1. Mac 側（ブリッジ）

```bash
python3.12 -m venv bridge/.venv
```

```bash
bridge/.venv/bin/pip install -r bridge/requirements.txt
```

```bash
bin/charm login
```

`login` は専用 Chrome に Duet と ChatGPT のタブを開きます。初回だけ手でログインしてください。

| コマンド | すること |
|---|---|
| `bin/charm doctor` | ログイン・音声認識・読み上げの確認 |
| `bin/charm serve` | ブリッジを起動（端末を使う間は動かしておく） |
| `bin/charm token` | 端末の `secrets.h` に書く 3 行を表示 |
| `bin/charm say "こんにちは"` | つながっている端末に読み上げさせる（動作確認用） |

端末なしで試すこともできます。

```bash
bridge/.venv/bin/python bridge/fake_device.py --say "今日やることは？"
```

### 2. 音声モデル

[chibi-tts](https://huggingface.co/simulacra-inc/chibi-tts) と [chibi-yomi](https://huggingface.co/simulacra-inc/chibi-yomi) のモデルを
`~/.p4x-charm/models/` に置きます（`chibi-tts-small/`、`chibi-yomi-base/`、`words.tsv`、端末用に `gguf/chibi-runtime/` の int4 版 2 つ）。
モデルはこのリポジトリには入っていません。

### 3. 端末側（ファームウェア）

1. `firmware/P4XCharm/secrets.example.h` を `secrets.h` という名前でコピーし、Wi-Fi の名前とパスワード、`bin/charm token` の 3 行を書く
2. 「USB-C Data/PwrIn」側のポートで Mac につなぎ、書き込む

```bash
firmware/build.sh upload
```

```bash
firmware/build.sh models
```

`models` は音声モデルを端末に書き込むもので、初回とモデル更新時だけで足ります。
書き込みに失敗するときは、USB をつないだまま電源ボタンを長押しし、緑の LED が点滅したら離してください。

## どこを編集すればよいか

| 変えたいもの | 編集する場所 |
|---|---|
| Wi-Fi、ブリッジの接続先 | `firmware/P4XCharm/secrets.h` |
| 定型文（「返信」に出る 5 つ） | `~/.p4x-charm/config.json` の `presets` |
| 声（mio / yamato）、話す速さ | `config.json` の `chibi_voice`、`chibi_speed` |
| エージェントへの前置き（「3 文以内で」など） | `config.json` の `voice_prefix` |
| メモのまとめ方、保存先 | `config.json` の `memo_prompt`、`memo_dir` |
| 音声認識のモデル、言語 | `config.json` の `whisper_model`、`language` |
| Duet / Dots の画面が変わって動かなくなったとき | `config.json` の `agents.duet` / `agents.dots`（入力欄や送信ボタンのセレクタ） |
| 別のエージェントを足す | `config.json` の `agents` に項目を足す |
| 画面の文言、ボタンの並び、色 | `firmware/P4XCharm/P4XCharm.ino` の `drawMain`、`drawPreset`、`accent` |
| 顔の形や動き | `P4XCharm.ino` の `drawFace` |
| 「話す」の上限（60 秒） | `P4XCharm.ino` の `ASK_LIMIT_MS`（ブリッジ側は 90 秒まで受け取る） |
| 音量の初期値 | `P4XCharm.ino` の `volume` |
| 画面が暗くなるまでの時間 | `P4XCharm.ino` の `DIM_AFTER_MS` |
| 端末内の音声合成（速度、メモリ） | `firmware/chibi-p4x/`（Rust）。変えたら `firmware/build.sh rust` |

`config.json` に書けるキーと初期値は、`bridge/bridge.py` の `DEFAULT_CONF` にすべて並んでいます。書いたキーだけが上書きされます。
ファームウェアを変えたあとは `firmware/build.sh upload`、`config.json` を変えたあとは `bin/charm serve` をやり直します。

## つながらないとき

画面が「Wi-Fi につないでいます」や「ブリッジに接続中…」のまま進まないときは、次の順で確かめます。

1. **ブリッジが動いているか**: Mac で `bin/charm serve` が動いたままになっているかを見ます。止まっていたら起動し直します。
2. **Mac の IP が変わっていないか**: `bin/charm doctor` が出す「Mac の LAN アドレス」を、`firmware/P4XCharm/secrets.h` の `BRIDGE_HOST` と見比べます。
3. **C6 アドオンを差し直す**: 上の 2 つが正常なら、端末の電源を完全に切り（USB も抜く）、Stamp-AddOn C6 を一度外して奥まで差し直してから電源を入れます。

バッテリーがあるので、USB を抜き差しするだけでは C6 の電源は切れません。必ず端末の電源を切ってください。

C6 が応答しなくなると、端末は約 15 秒ごとに再起動を繰り返し、たまに数秒だけつながります。シリアル（115200 bps）には次の行が出ます。

```
E (2609) H_SDIO_DRV: failed to read registers
rst:0xc (SW_CPU_RESET)
```

この状態は 2 度起き、1 度目は何もせずに直り、2 度目は差し直しで直りました。通信速度を落とす、C6 の電源やリセット線をソフトから入れ直す、はどれも効きませんでした。差し直しても繰り返すなら、アドオン自体の不良を疑ってください。

アプリ本体と切り分けたいときは、Wi-Fi だけを試す `firmware/WifiProbe/` を書き込むと、同じ行が出るかどうかで判断できます。

## フォルダの中身

| 場所 | 中身 |
|---|---|
| `bridge/bridge.py` | Mac のブリッジ（端末との通信、音声認識、Chrome の操作、読み上げ） |
| `bridge/fake_device.py` | 端末の代役（端末なしでブリッジを試す） |
| `bin/charm` | ブリッジを起動するコマンド |
| `firmware/P4XCharm/` | 端末のファームウェア（Arduino） |
| `firmware/chibi-p4x/` | 端末内の音声合成（Rust）。`vendor/` は chibi-runtime を取り込んで手を入れたもの |
| `firmware/ChibiP4X/` | 上をビルドしたライブラリを Arduino から使うための包み |
| `firmware/ChibiBench/`、`MemBench/`、`WifiProbe/` | 速度の計測と、不調の切り分けに使うスケッチ |
| `firmware/build.sh` | ビルドと書き込み |
| `docs/internals.md` | 端末内の音声合成のしくみ、元ソースとの差分、確認できていること |

## いまの状態（2026-12-26）

- **動いているもの**: 話す → 文字起こし → Claude Duet → 返事の表示と読み上げ、メモ録音、端末内での音声合成
- **端末内の音声合成は遅い**: 実時間の約 0.5 倍です（4 秒の文を作るのに約 8 秒）。1 文ずつ、できた順に鳴らすので、文と文の間が空きます。「返信」画面で「Mac」に切り替えると、Mac で作った声をすぐ鳴らします
- **確かめていないもの**: ChatGPT Dots（セレクタは通常の ChatGPT 画面からの推定）、新着通知の検出、電池での連続使用時間
- **既知の不具合**: C6 アドオンが応答しなくなり、再起動を繰り返したことが 2 度あります（対処は「[つながらないとき](#つながらないとき)」）

くわしくは [docs/internals.md](docs/internals.md) にあります。

## ライセンスと出どころ

- 端末内の音声合成は [chibi-runtime](https://github.com/simulacra-inc/chibi-runtime)（Apache-2.0、rev 5108208）を `firmware/chibi-p4x/vendor/` に取り込み、ESP32-P4 向けに変更したものです。変更点は [docs/internals.md](docs/internals.md) と [docs/chibi-runtime-5108208.patch](docs/chibi-runtime-5108208.patch) にあります
- 音声モデル [chibi-tts](https://github.com/simulacra-inc/chibi-tts) と [chibi-yomi](https://github.com/simulacra-inc/chibi-yomi) は Apache-2.0 です（このリポジトリには入っていません）
- このリポジトリ全体は Apache License 2.0 です（[LICENSE](LICENSE)、[NOTICE](NOTICE)）。使って配布するときは、著作権表示と NOTICE を残し、変更したファイルにはその旨を書いてください
