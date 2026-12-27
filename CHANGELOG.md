# Changelog / パッチノート（`v1.0.0.0` → `v1.2.1`）

WATERFALL NU-DDC（XMOS XU208 / `USB\VID_20B1&PID_3066`）向け非公式・個人制作 Windows 10/11 x64 カスタム USB Audio 2.0 ドライバの、初期スクラッチ開発（`v1.0.0.0`）から公開版（`v1.2.1`）までの全更新履歴です。  
USB Audio Class 2.0（UAC2）標準仕様に基づく独自実装（GNU GPL v3.0）であり、XMOS / Thesycon / JLsounds 製ドライバのコードやバイナリは一切含みません。

> `v1.0.0.0` 〜 `v1.1.0.21` は個人開発フェーズの更新履歴、`v1.2.0` 以降が一般公開向け **Public Edition** です。

---

## `v1.2.1`（2026-12-28）

ABI・GUI レイアウト・ホット DPC 6 関数サイズ（`+0 B`）・非ページ `.text` サイズ（`+0 B`）を一切膨らませず、カーネル・WaveRT・ASIO・CLI・GUI・インストーラ全体の静音性・信頼性・正直診断を引き上げたメンテナンスアップデートです。

### カーネル ＆ WaveRT 改善・修正（`nuddc_drv.sys` / `nuddc_ks.sys`）
- **Hybrid 版：WASAPI オープン時の早期 ASIO 排他チェック**：ASIO 再生中に Windows / `audiodg.exe` が WaveRT ピンを開こうとした際、Hot `SpinLock` 取得や連続 WaveRT バッファ確保／解放（全コア TLB Shootdown IPI）を走らせる前に `NuddcKsOpenWaveRtStream` 段階で即座に `STATUS_DEVICE_BUSY` を返すよう改善。
- **完全分岐レス `NuddcRoundShift64`（定常 `lfence` 完全撤去）**：符号付き分岐を排除した完全分岐レス丸め右シフトへ刷新し、`INT64_MIN`/`INT64_MAX` 境界の符号付きオーバーフロー UB を根絶するとともに、`NuddcRoundShift64` の `lfence` を 0 化、フィードバック更新定常経路の動的 `lfence` をゼロ化。
- **`Crystal Lock` 正直クリア ＆ Contiguous FB 連続空窓検知 ＆ S3 ラッチ解除**：
  - Sparse FB フォールバック時・FB 喪失時・停止時・ライブ設定変更時の `CrystalLocked` / `CrystalStableCount` / `RateDot16_48` クリアを `NuddcPacingClearCrystalLock` へ統一し、クロック喪失後の `● LOCK` 固着を防止。
  - Contiguous FB モードで連続空窓（64 ms = 4 連続 16 ms 窓）を検知した際にロックを正直クリア（1〜3 回の通常 USB ジッタでは誤解除しない）。
  - ハードウェア再初期化・S3 スリープ復帰（`D0Entry`）・再接続時に `FbSparseFallbackLatched` / `FbSparseConsecZeroLen` を初期化し、一時的な揺らぎ後の 1 kHz FB 永久固着を解消（コントローラ依存の `ChainedMdlFallbackLatched` は維持）。
- **競合・エッジケース修正**：ライブチューニング CAS の `StreamState`/`RequestedPrerollMs`/`ClampedFlags` 検証拡張、WASAPI 停止時の `ActiveStreamOwner` 先行解放、URB 送信失敗時の偽完了カウント防止、S3 休止（`SUSPENDED`）中の明示的 `STOP` 遷移、抜去時クロックロック待機即離脱、WaveRT `SetWritePacket` の D0 復帰失敗ガードを追加。

### ASIO 改善 ＆ 修正（`nuddc_asio64.dll` / `nuddc_asio32.dll`）
- **192 KB 固定 VA 予約＋単調 `MEM_COMMIT` ＆ 曲間 `.text`/`this` ピン保持**：
  - `PersistentVaBuffer` を固定 192 KB `MEM_RESERVE`＋単調差分 `MEM_COMMIT` へ刷新し、曲間のレート上昇（`1024→2048→4096→7056→8192`）で `VirtualFree(MEM_RELEASE)` による全コア TLB Shootdown IPI をゼロ化（`>192 KB` フォールバック・エラーコード保持対応）。
  - 冪等な RAII ガード `PersistentObjectAndCodePin` により、`disposeBuffers()` → `createBuffers()` の曲間切替で `this` と DLL `.text` の `VirtualLock` を保持し PE 再パース・syscall 反復を排除（`Shutdown()`・デバイス切断時・デストラクタで確実解放）。
  - `createBuffers()` バッファ確保失敗時の `GetLastError()` 上書きバグと、デバイス切断（`!OpenDeviceHandle()`）時の VA・ピン未解放バグを修正。
- **ASIO RT スレッドの `ResumeThread` 前 CPU 事前ピン ＆ 既定 `auto` 保護**：明示的な CPU ピン指定時に `CreateThread(CREATE_SUSPENDED)` 後・`ResumeThread` 前に事前アフィニティ適用を行い、起動直後の初期化および 32 KB スタック事前タッチの初期コア移動を排除。公開版既定 `auto` 起動時はホスト DAW / OS の CPU Set・アフィニティ設定へ一切介入しません。
- **競合・安全性修正**：`ResumeThread` 前の `m_running` 公開、レイテンシ通知スレッドの世代管理 CAS・優先バッファ世代スナップショット、レジストリ監視キー削除時の `HKEY` リーク修正、`DllRelease` 下限飽和 CAS、`Scalar` 無音充填の純整数化、`ReadInterpolatedPosition` のオーバーフロー安全化を実施。

### コントロールパネル ＆ CLI 修正（`gui/NuddcPanel.exe` / `nuddc-ctl.exe`）
- **バージョン比較の数値化 ＆ INF `DriverVer` パース厳格化**：ヘッダ更新バッジ判定を `Version.TryParse` ベースの数値比較（`IsNewerDriverVersion`）へ変更し、稼働中ドライバがパッケージ版より新しい場合の誤表示を防止。INF パースも `DriverVer` キー厳密一致へ修正。
- **プリセット切替時の `--asio-cpu` 設定保護 ＆ CLI 堅牢化**：`nuddc-ctl preset`（GUI の音質モード切替を含む）で明示的に指定済みの ASIO CPU ピン設定が `auto` へ上書きされないよう修正（未指定の既定 `auto` はそのまま維持）。`compat` エイリアス表記統一、厳格な 64-bit 数値検証、トランザクショナルな `ParseTuneArgs`、`REG_EXPAND_SZ` 展開にも対応。
- **GUI エラー診断・ライブ監視・終了クリーンアップ修正**：`uninstall.ps1` の `[FAILED]` 行抽出と公開版スクリプトエラー文言整合、PnP エラー（`ProblemCode != 0`）・未応答時の赤／警告ステータス表示、USB 再接続後のライブ監視固着解消、`TelemetryLeaseHandle`・`HwndSource`・`SessionEnding` の確実な解放を実装。

### インストーラ・ランチャー・パッケージング堅牢化（`scripts\*` / `*.cmd` / `build_public.ps1`）
- **親ドライバ健全性の先行検証 ＆ PnP エラー分類修正**：`install_or_switch.ps1` で Hybrid 子デバイス待機より前に親 `nuddc_drv` のバインド・`ProblemCode` を検証し、親の Code 52 や WHQL OEM 優先による失敗が誤って `3010` 扱いになる不具合を解消。あわせて Code 52 以外の `ProblemCode` に `testsigning` 注記が付かないよう修正し、必須ファイル確認を証明書登録前に実施。
- **アンインストール時の CWD ロック回避 ＆ クリーンアップ強化**：`uninstall.ps1` の自動昇格時作業ディレクトリを `TEMP` へ変更し、`Unregister-NuddcPublicUserSpace` でも削除前に作業ディレクトリを退避して `Program Files\NUDDC_Unofficial` の自己ロック（不要な `3010`）を防止。`ProgramData` 削除・証明書ストア参照・WoW64 `regsvr32` 存在確認のエラー処理を厳格化。
- **ランチャー ＆ ビルドスクリプト衛生強化**：`5_状態確認と診断.cmd` の UTF-8 表示対応（`chcp 65001`）と負終了コード伝播、`0_コントロールパネルを開く.cmd` の起動失敗検知、`ProgramW6432` 参照、`System32\fltmc.exe` / `pnputil.exe` フルパス化、`build_public.ps1` の CNG 秘密鍵即時削除（`-DeleteKey`）・PFX パスワードログ伏字・`[ ]` パス対応・既定 ASIO SDK フォルダ除外・`win64.zip` への `CHANGELOG.md` 同梱を実施。

---

## `v1.2.0`（2026-12-26 — Public Edition 初回公開版）

個人開発版（`v1.1.0.21`）をベースに、汎用 Windows 10 (2004+) / Windows 11 x64 環境で安全に導入・運用・完全アンインストールできるよう大規模リファクタリングおよび汎用環境監査（全 22 件改修）を実施した初回公開版です。

### 公開版アーキテクチャ・ライセンス・配布対応
- **GNU GPL v3.0 オープンソース公開**：完全ソースアーカイブ・ビルド手順（`BUILDING.md`）・`LICENSE`・`THIRD_PARTY_NOTICES.txt`・`SHA256SUMS.txt` を整備。
- **使い捨て公開用テスト証明書**：`CN=NUDDC-Unofficial-PublicTest-v1.2.0`（`-2 日` 時刻ズレマージン付・署名直後に秘密鍵を完全破棄・アンインストール時に証明書ストアから自動削除）。
- **非破壊導入 ＆ 完全アンインストール**：既存の他社ドライバのコピー・退避を行わず、アンインストール時にカスタムドライバ・ASIO COM 登録・`Program Files\NUDDC_Unofficial`・公開用テスト証明書を一括削除して元のドライバ（または Windows 標準ドライバ）へ自動復帰（使用中ファイルは再起動削除予約 `Code 3010` 対応）。
- **ユーザー空間バイナリの完全静的 CRT リンク（`/MT`）**：Visual C++ Redistributable なしで動作（ローカルパス漏洩 0）。

### 汎用環境監査・デグレ修正（Critical 2 / High 9 / Medium 11 — 全 22 件解消）
- **インストーラ ＆ `.cmd` 堅牢化**：PowerShell 5.1 `StrictMode` での 0/1 台デバイス配列展開クラッシュ解消、括弧 `)`・`&`・`[ ]` を含むパス対応、全 6 本の `.cmd` CRLF 統一、MOTW（`Unblock-File`）対応、WHQL 署名済み OEM ドライバ環境での確実な切替検証、Hybrid KS 子デバイス強制バインド完走保証。
- **他社製 DAC 誤導入自動ブロック（`SAFETY BLOCK`）**：同一 USB ID（`VID_20B1&PID_3066`）を使う他社製品への誤導入を単語境界照合＋GUI 専用案内で自動遮断。
- **汎用 CPU / xHCI 耐性強化**：
  - ASIO CPU 割当の既定を汎用 PC 向け **`auto`（OS 任せ）** へ統一（プリセット切替時の上書き防止・`--asio-cpu keep` 修正・ライブ切替即時起床）。
  - 汎用 xHCI / USB4 / Thunderbolt 環境向けに OUT `BAD_START_FRAME` 保護・Chained MDL サーキットブレーカー・ドライバキーへの設定永続化ミラーを追加。
  - 352.8 / 384 kHz 再生時およびプリセット適用時に永続要求値（`16 ms / K=6`）が `4 ms / K=4` へ恒久劣化しないよう修正（実行時クランプのみ作用）。
  - `NUDDC_CLAMP_PACING_MODE`（`Blk16` 自動降格通知）・`NUDDC_CLAMP_ZERO_COPY`・`EffectiveFbUrbMs` 実態表示を追加。
- **ASIO / WASAPI / GUI 互換性強化**：
  - ASIO の不要な `HARDWS_MIN_ENABLE` 先行設定を抑制（RAM 再生プレーヤー／大規模 DAW との共存改善）、ライブ変更時の `kAsioLatenciesChanged` / `kAsioResetRequest` 通知対応。
  - WASAPI 共有境界条件（`KSSTATE_RUN` 先行時のプリロール誤適用）および S3 / Modern Standby 復帰失敗時のイベント未起床を修正。
  - WPF GUI の High-DPI Per-Monitor V2 対応・画面枠クランプ・`互換・比較用` からの 1 項目変更時 `TelemetryMode=1` 残留防止・`Rate Preroll` クランプ中の表示保護。
- **公開前検証ゲート全通過**：CTest `85/85 PASS`・WPF GUI `--self-test` PASS（100/125/150% DPI 0 クリップ）・`InfVerif` `6/6 VALID`・`ApiValidator` Universal DDI `2/2 PASS`・`Inf2Cat` `3/3 PASS`。

---

## `v1.1.0.21`（2026-12-24 〜 2026-12-25 — 個人開発フェーズ最終確定版）

純正 `XU208` FW 上の純ドライバとしての信頼性・安全保護・正直診断を完成させたバージョンです。

### 新機能・安全保護（6 点強化 ＋ K7 / `IOCTL 0x808`）
- **署名検証 ＆ 5 秒自動ロールバック（B-1）**：`.cat` に加え `.sys` 埋め込み署名・カタログ⇔`.sys` ハッシュ結合を厳格検証。未署名ビルド時のロック隔離と、切替後 5 秒起動失敗時の自動ロールバックを実装。
- **ハンドル寿命連動 `TelemetryLease`（B-2 / `IOCTL 0x807`）**：`ActiveTuning.TelemetryMode` を改変せず監視クライアントのハンドル寿命だけで一時監視を有効化し、強制終了時も確実に静音モードへ自動復帰。
- **Silent モード初回 DPC コア捕捉（B-3）**：静音運用中でも初回 DPC の 1 回だけ `LastDpcCpuCore` を記録（定常 0 ns）。
- **カーネル実測 `Crystal Lock` / `Type-2` 状態公開（B-4）**：`ExtFlags` bit 13 / 14 に実測ロック状態を公開し、GUI の `Crystal Lock` バーを実測 3 状態（`● 待機` → `◎ 追従中` → `● LOCK`）へ刷新。
- **EP0 クロック待機の中断可能化（C-2）**：`HwAbortEvent`＋指数バックオフ（`2→4→8→16 ms`）で抜去・スリープ突入時の EP0 待機を即時中断。
- **S3 スリープ 2 段階安全復帰（C-3 / `NUDDC_STATE_SUSPENDED = 6`）**：`D0Exit` 時は SHM へ `SUSPENDED` を無通知公開し、`D0Entry` 確定後に遷移・起床。
- **K7 FB 連続途絶時の自動安全停止ガード** ＆ **`IOCTL_NUDDC_GET_ASIO_INFO`（`0x808`）**、GUI 静粛スナップショット帯を追加。

### 修正・ハードニング・整理
- **GUI / CLI の `<4 GB` DMA 正直表示修正**：ASIO Zero-Copy SHM（`ZwCreateSection` 64-bit SG DMA）稼働時の `0x52` 表示を `SHM 64b-SG / Pool<4GB` へ修正。
- **ゴールドマスター監査ハードニング**：`EvtFileCleanup` 競合根絶、定常 Zero-Copy Hot-6 DPC の推移的 `memset` / XMM 完全ゼロ化、Sparse FB 定常経路の `lfence = 0` 化（ホット DPC 6 関数合計 `7,332 B < 8 KB` 維持）、ASIO MTA 再帰 `stop()` 保護・遅延キャッシュ atomic 化、`nuddc-ctl.exe` x64 `/CETCOMPAT` 化。
- 旧互換ラッパー・未使用コード・GUI の死コード 159 行を削除。

---

## `v1.1.0.20`（2026-12-24）

- **オプトイン第 3 ペーシング `Infra-Pace Blk16`（`--pacing blk16`）実装**：`16 ms` URB（128 パケット・192 kHz 以下）厳密ゲート下で 44.1 kHz 系の `±1 fr` 変動を 16 ms 枠中央プラトーへ集約（0 乗算・0 除算・144 B コールド配置・常時 100% ビットパーフェクト・ライブ切替対応、`< 16 ms` 時は自動 `高精度 (DS1)` 復帰）。GUI の `Pacing` を 3 択プルダウンへ統合。
- **実機計測クローズ**：A1 hop 実機 22,944 回で衝突 `0 / 22,944` を確認、ETW 計測で `125.38 ISR/s`（`126 µs` ペア `338/338`・外れ値 0）による `baseFrame + 16` 理論最短および深層 C-State `62.5 Hz` 統合を実証。

---

## `v1.1.0.19`（2026-12-24）

- **【撤去】USB 2.0 NRZI 因果プローブを全層から完全撤去**：`v1.1.0.17〜18` で試験導入していた非ビットパーフェクト検証経路を全層から削除し、**常時 100% ビットパーフェクト**へ収束。GUI を詳細 15 項目＋自動連動 `Crystal Lock` の簡潔構成へ確定。

---

## `v1.1.0.18`（2026-12-24）

- 独立監査 10 件改修：**全ホット OUT / FB DPC 6 関数の完全 `0 XMM / YMM` 化**（`NuddcInitRequestReuseParamsNoXmm`）。
- Compact Ring のライブ `ASIO Batch` 余力常時確保と 2 の冪実効スナップ（例：`176.4 kHz / 7056 → 2x`）、ビルド時の旧生成物自動剪定を実装。

---

## `v1.1.0.17`（2026-12-24）

- **`0-SIMD-NT (純整数 MOVNTI)` ASIO 変換モード追加**（`--simd no-simd-nt`：XMM/YMM/ZMM 不使用＋キャッシュ非経由ノンテンポラル書込 `movnti` + `sfence`）。
- **`Harmonic Sync` バッファ ＆ 8 サンプル粒度化**：`kBufferGranularity` を `64 → 8` へ拡張し、16 ms USB 周期に完全同期するバッファ（`3528 / 3072 / 7056 / 6144`）を自動選択可能に。
- **`ASIO Batch` まとめ補充（`1x / 2x / 4x / 8x`）追加**（再生専用・CPU 起床／IPI を最大 1/8 削減）。
- ホットパス境界を **「ホット DPC 6 関数 `< 8 KB`」** へ正式化。

---

## `v1.1.0.16`（2026-12-24）

- **真の `0-SIMD (純整数 GPR)` ASIO 変換モード追加**（`--simd no-simd`・逆アセンブル `0 XMM` 実証）。
- **`HARDWS_MIN` ＋ `PrefetchVirtualMemory`** による ASIO バッファ事前ページイン強化。
- **ASIO ダブルバッファ永続 VA 再利用（`PersistentVaBuffer`）**：曲間の `VirtualFree` による TLB Shootdown をゼロ化。

---

## `v1.1.0.15`（2026-12-24）

- **ASIO ユーザー空間 `VirtualLock` 3 点強化**：二重バッファの WS 拡張リトライ、`NuddcAsioDriver` 本体の専用ページ固定、ゼロ例外 PE パーサ＋参照カウント付き DLL `.text`（約 36 KB）固定。
- ASIO ワーカーの 64 KB スタック事前コミット／32 KB 事前タッチ、再生中限定のプロセス `HighQoS` / `MemoryPriority = NORMAL` 自動復元。

---

## `v1.1.0.14`（2026-12-23）

- **Sparse FB 境界衝突（`pktLen == 0`）の位相ホップを `+8 ms → +1 ms` へ修正（A1）**：16 ms OUT URB 時の 128-SOF 境界衝突で 62.5 Hz 送受信統合が永久 125 Hz へ分断される現象を解消。
- **ASIO スレッドアフィニティの正直報告修正**：外部アフィニティ制御ツール等によるハード `ProcessAffinityMask` 固定時に `ActiveAsioCpuIndex` が虚偽報告されていた不具合を修正。

---

## `v1.1.0.13`（2026-12-23）

- **`Type-2 α-β` 温度ドリフト追従トラッカー（S1-A）**：`Crystal Lock` 中の線形温度ドリフト追従遅れを 75〜300 倍圧縮（0 除算・0 FPU）。
- **系統共有クロスレート PPM キャッシュ**：`44.1x` 系／`48x` 系内でオクターブ変換キャッシュを共有し、同系統の異レート切替時も初回 `0.00 s` ロックを実現。
- **`0-DIV C¹` 3 次スムーズステップ停止フェード（S3-A）**：停止ポストロールから除算（`idiv`）を完全排除し、3 次曲線フェードで停止高調波を `-17.2〜-25.5 dB` 低減。

---

## `v1.1.0.12`（2026-12-23）

- **全層バグ堅牢化 31 件**：P0 修正（`NuddcExpandPcmFramesToS32` を `PAGE` から非ページ `.text` へ移設）、P1 修正 11 件（CAS 16 回 `STATUS_RETRY`・ASIO COM `ThreadingModel = "Both"`・WaveRT `StreamError` 伝播＆`> 4 MB` 拒否・GUI 診断窓ライブ監視の競合遮断・`--keep-telemetry` 追加・DFU 安全強化ほか）、P2 修正 19 件（GUI `Crystal Lock` 自動連動表示＆解説ハイライトほか）。

---

## `v1.1.0.11`（2026-12-22 / Wave 10）

- **WASAPI 排他・共有 5 大強化（Hybrid 版）**：ネイティブ `16-bit` / `24-bit packed` PCM 純整数 MSB 詰め展開（32-bit Zero-Copy 優先維持）、厳密 `gcd` 通知遅延ガード付き WaveRT クランプ、WASAPI 排他 `8〜16 ms` レート切替無音プリロール対応、`KSSTATE_STOP` 真遷移時のバッファゼロクリア、`FullRangeSpeakers` / `PhysicalSpeakers = 0x03` 設定。

---

## `v1.1.0.10`（2026-12-22 / Wave 9）

- **カーネル詳細設定のハードウェアキー自動永続化（`PersistedTuningV1` / 68 B・FNV-1a 検証付）**：再起動・電源入れ直し後も設定を自動復元（起動時は常に `TelemetryMode = 0` 静音強制）。
- **352.8 / 384 kHz の上限を `URB 4 ms / FB 16 ms` へ解放**（IRQ を 500 → 250 Hz へ半減）、`極限静音` 既定を **`16 ms`**（62.5 Hz）へ統一。
- ASIO `SSE2-NT` 無音経路統一、`start()` 0-syscall 化、`IASIO::controlPanel()` からの `NuddcPanel.exe` 直接起動に対応。

---

## `v1.1.0.8` 〜 `v1.1.0.9`（2026-12-22 / Wave 7〜8）

- **OUT URB 1 パス直接生成**、DPC スタック 72.6% 削減（`0x5F0 → 0x190`）・`/GS = 0`・`IoGetStackLimits = 0` 化、DPC コールド分岐の全アウトライン化＆制御関数の `PAGE` 退避（静的 IRQL 検査確立）。
- **ASIO ホットループ最適化**：`ActiveTuningGen` 単一ロード、`LOCK AND = 0`、10 MHz QPC 0 除算補間、コンパクトリング実使用範囲限定 `VirtualLock`（`528 KB → 132 KB`）。

---

## `v1.1.0.6` 〜 `v1.1.0.7`（2026-12-22 / Wave 5〜6）

- コールド制御関数の `PAGE` 退避＆ホット `/Ot`・コールド `/O1` 最適化分離、同一レート `<4 GB` DMA / MDL / URB プール再利用、ASIO 最大バッファ `8192` フレーム拡張（`4096 → 8192`）。
- **【撤去】ブラインド ABX 機能を全層から完全撤去**：カーネルの `WdfTimer` / `WdfWorkItem` と CLI の `bcrypt.dll` 依存をゼロ化、GUI から 1,476 行削減。

---

## `v1.1.0.4` 〜 `v1.1.0.5`（2026-12-22 / Wave 3〜4）

- **Chained MDL GUID 誤記修正**：WDK 公式 `GUID_USB_CAPABILITY_CHAINED_MDLS` へ修正し、実機での **100.000% Zero-Copy**（リング終端折返しコピー 0）を解放。
- **Sparse FB 位相整列（`baseFrame + UrbMs`）**、**2 段階アダプティブ水晶ロック（`k = 6 → 8` ＋ `k_mon = 4` 25 ppm 脱出）**、**クリックレス停止ポストロール**、**動的コンパクト ASIO リング**、**ASIO 単一 `WaitForSingleObject` 待機化**、`HighQoS`＋`ThreadMemoryPriority = NORMAL`、`nuddc_ks.sys` ホット 3 関数 `/GS = 0` 化。
- 修正：WASAPI `PAUSE→RUN` 二重再生／古い QPC 残留、無音後停止プチノイズ、WASAPI 排他 `<3 ms` バッファ不足、x86 ASIO False Sharing。

---

## `v1.1.0.1` 〜 `v1.1.0.3`（2026-12-21）

- **実機開通 2 大障害解消（`v1.1.0.1`）**：WASAPI `DeviceState = 4` および ASIO `err = 1306` を修正。WPF 単一画面ライトテーマ GUI へ刷新。
- **第 1 回全方位バグ監査（55 件改修 / `v1.1.0.2`）** ＆ **第 2 回レッドチーム監査（15 件改修 / `v1.1.0.3`）**：
  - **【設計撤回・BSOD 根絶】** 初期の UserMode `MmMapLockedPagesSpecifyCache` 直接マップ SHM を撤回し、カーネル所有 `ZwCreateSection`＋`MmMapViewInSystemSpace`＋`MmProbeAndLockPages` へ全面置換（`0x76 / 0x1A / 0x4E` BSOD と物理ページ UAF を根絶）。
  - URB 完了ルーチンの `+1` 実行ピン保護、ASIO `kAsioResetRequest` 非同期分離、使用中 ASIO DLL のアトミック・リネーム置換、既存ドライバへの確実な復元手順を確立。

---

## `v1.0.0.0` 〜 `v1.1.0.0`（2026-12-20 〜 2026-12-21 / Wave 1〜2）

- **完全スクラッチ基盤構築**：再生専用 KMDF 1.31 親ドライバ（`nuddc_drv.sys`）、Dual Edition（ASIO 専用 / Hybrid WaveRT `nuddc_ks.sys`）、ASIO 2.2 COM DLL（x64/x86）、CLI（`nuddc-ctl.exe`）、非常駐 WPF GUI（`NuddcPanel.exe`）をゼロから構築。
- **UAC2 動的ディスクリプタ解析**、**Feature Unit 10 ビットパーフェクト保護（0 dB / アンミュート固定）**、**IF 2（XMOS DFU）完全隔離**。
- **USBD Contract 602（`"XRB."` 最速パス）**、**Sparse 1 パケット 62.5 Hz FB IN**、**16 ms（128 パケット）Isoch OUT URB**、**`<4 GB` 物理連続 DMA プール**、**WASAPI Lock-Free `PosSnap` / `ProdLine`**、**レート別 PPM キャッシュ**、**レート切替無音プリロール**、**FB 16 倍重複投入バグ修正**の土台を確立。
