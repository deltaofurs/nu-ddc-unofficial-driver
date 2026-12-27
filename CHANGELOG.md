# Changelog / パッチノート

## `v1.2.0`（2026-12-26 — Public Edition 初回公開版）

WATERFALL NU-DDC（XMOS XU208 / `USB\VID_20B1&PID_3066`）向けの、非公式・個人制作 Windows 10 (2004+) / Windows 11 x64 カスタム USB Audio 2.0 ドライバの初回公開版です。  
USB Audio Class 2.0（UAC2）標準仕様に基づく完全独自実装（GNU GPL v3.0）であり、XMOS / Thesycon / JLsounds 製ドライバのコードやバイナリは一切含みません。

---

### カーネルドライバ ＆ オーディオエンジン（`nuddc_drv.sys` / `nuddc_ks.sys`）
- **PCM 専用・常時 100% ビットパーフェクト再生**
  - 対応レート：44.1 / 48 / 88.2 / 96 / 176.4 / 192 / 352.8 / 384 kHz・32-bit PCM（DSD / DoP 非対応）
- **Dual Edition（1 クリック切替）**
  - **Hybrid 版（おすすめ）**：ASIO 2.2 ＋ 独自極小 WaveRT 子ドライバ（`nuddc_ks.sys`）による WASAPI（共有 / 排他対応、32-bit Zero-Copy 最優先 ＋ ネイティブ 16-bit / 24-bit packed 純整数展開、本デバイス既定 `Disable_SysFx=1`［手動 ON 可］、ASIO / WASAPI 間の排他オーナーロック保護）
  - **Direct 版**：WDM / KS / WASAPI を完全排除した ASIO 専用最小構成
- **極小・高効率 KMDF 1.31 実装（Universal DDI / HVCI 準拠）**
  - **Zero-Copy Partial-MDL ＋ Chained Partial-MDL** 対応（非対応 xHCI コントローラ向け自動フォールバック・サーキットブレーカー付）
  - **16 ms（128 パケット）Isoch OUT URB**（192 kHz 以下・352.8/384 kHz は安全上限 4 ms へ自動調整）＆ **疎フィードバック（1-pkt 16 ms / 62.5 Hz）**＋ 3 重自動フォールバック・`+1 ms` 境界衝突回避
  - **2 段階アダプティブ水晶ロック（`Crystal Lock`）**：Q16.48 3 点 Hampel スパイク除去 ＋ 臨界減衰 `Type-2 α-β` 温度ドリフト追従（`k = 6 → 8`、25 ppm 即時脱出）＆ `44.1x / 48x` 系統共有クロスレート PPM キャッシュ
  - **サンプル配分方式（再生中ライブ切替）**：1 次 ΔΣ（高精度）＋ オプトイン **`Infra-Pace Blk16`**（16 ms 128-pkt 中央プラトー集中配分、`< 16 ms` 時は自動高精度復帰）
- **クリックノイズ・ハードウェア・電源安全保護**
  - レート切替時のみデジタル無音プリロール（既定 40 ms）＋ 停止時 `0-DIV C¹` 3 次曲線フェードポストロール
  - 再生中 EP0 完全無通信、Feature Unit 10 の `0 dB` / アンミュート保護、**IF 2（XMOS DFU）完全隔離**
  - 厳密 `gcd` 遅延ガード付き WaveRT 安全クランプ（音切れ・DMA 上書き防止）、S3 / Modern Standby 2 段階安全復帰（`NUDDC_STATE_SUSPENDED`）、EP0 待機即時中断、FB 連続喪失時の自動安全停止ガード
  - ハードウェアキー＋ドライバキーへの設定自動永続化（再起動・USB ポート変更後も設定を維持、352.8/384 kHz 再生後も要求値 `16 ms / K=6` を保持）

### ASIO 2.2 ランタイム（`nuddc_asio64.dll` / `nuddc_asio32.dll`）
- x64 / x86 両対応・独立 CLSID（`NU-DDC Unofficial Minimal`）・`ThreadingModel="Both"`（STA / MTA 両対応）・静的 CRT リンク（VC++ Redistributable 不要）・x64 `/CETCOMPAT`
- 最大 `8192` フレーム・8 サンプル刻み、`Harmonic Sync`（16 ms URB 同期バッファ `3528 / 3072 / 7056 / 6144`）、`ASIO Batch` まとめ補充（`1x / 2x / 4x / 8x`）
- 再生中ライブ切替可能な 5 種の変換命令：`SSE2` / `SSE2-NT` / `0-SIMD (純整数)` / `0-SIMD-NT (純整数 MOVNTI)` / `AVX2`
- 汎用環境向け既定 `TargetAsioCpu = auto`（OS 任せ・CLI から任意コア固定や `keep` も可）
- 単一 `WaitForSingleObject` 待機、永続 VA 再利用、バッファ変更時の `kAsioLatenciesChanged` / `kAsioResetRequest` 通知、`IASIO::controlPanel()` からの GUI 直接起動

### GUI コントロールパネル（`gui\NuddcPanel.exe`）＆ CLI（`nuddc-ctl.exe`）
- **非常駐ライト WPF GUI**（追加ランタイム不要・常駐タイマー 0・High-DPI Per-Monitor V2 対応・画面枠クランプ付）
  - 1 画面から **Hybrid 版 / Direct 版 / アンインストール切替**、**音質モード 5 択**（`極限静音` / `バランス` / `低遅延` / `互換・比較用` / `カスタム保存`）、**ASIO バッファ**、**詳細設定 15 項目（再生中ライブ切替＋日本語ガイド）**、カーネル実測 3 状態 **`Crystal Lock`** 表示を一括操作
  - **診断・ログウィンドウ**：静音のまま確認できるスナップショット帯、総合診断（`caps` / `stats` / `diag`）、ハンドル寿命連動 `TelemetryLease` による安全な一時ライブ監視（終了・強制終了時も自動で静音モードへ復帰）
- **軽量 CLI（`nuddc-ctl.exe`）**：UAC 不要・全 19 チューニングオプション・静的 CRT リンク・x64 `/CETCOMPAT`

### 導入・アンインストール安全性 ＆ 品質検証
- **他社製 DAC 誤導入自動ブロック（`SAFETY BLOCK`）**：同一 USB ID（`VID_20B1&PID_3066`）を使う他社製品への誤導入を自動遮断
- **非破壊導入 ＆ 完全アンインストール**：既存の他社ドライバのコピー・退避は行わず、アンインストール時にカスタムドライバ・ASIO COM 登録・`Program Files\NUDDC_Unofficial`・公開用テスト証明書を一括削除し、元のドライバまたは Windows 標準ドライバへ自動復帰（使用中ファイルは再起動削除予約 `Code 3010` 対応）
- **公開用使い捨てテスト証明書**：`CN=NUDDC-Unofficial-PublicTest-v1.2.0`（Thumbprint: `E03CE0D716FB7D2850C376E7575B238222046FF3`、`-2 日` 時刻ズレマージン付・署名直後に秘密鍵を完全破棄）
- **公開前検証ゲート全通過**：CTest `85/85 PASS`・WPF GUI `--self-test` PASS（100/125/150% DPI 0 クリップ）・`InfVerif` `6/6 VALID`・`ApiValidator` Universal DDI `2/2 PASS`・`Inf2Cat` `3/3 PASS`・ローカルパス漏洩 0

### 既知の仕様・前提条件
- 有料の Microsoft WHQL / EV 署名を取得していないため、導入には Windows の **テスト署名モード（`bcdedit /set testsigning on`、Windows 11 では Secure Boot 無効化）** が必須です。テスト署名モード中はカーネルアンチチート搭載ゲームが起動できません。
- 352.8 / 384 kHz 再生時は XMOS 内部 FIFO 保護のため自動で `URB 4 ms / FB 16 ms` に調整され、WASAPI 共有モードや小バッファの WASAPI 排他モードでは音切れ防止のため自動で安全な URB 長へクランプされます。
