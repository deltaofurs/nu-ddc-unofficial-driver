# Changelog / パッチノート（`v1.0.0.0` → `v1.2.2`）

WATERFALL NU-DDC（XMOS XU208 / `USB\VID_20B1&PID_3066`）向け非公式・個人制作 Windows 10/11 x64 カスタム USB Audio 2.0 ドライバの、初期スクラッチ開発（`v1.0.0.0`）から公開版（`v1.2.2`）までの全更新履歴です。  
USB Audio Class 2.0（UAC2）標準仕様に基づく独自実装（GNU GPL v3.0）であり、XMOS / Thesycon / JLsounds 製ドライバのコードやバイナリは一切含みません。

> `v1.0.0.0` 〜 `v1.1.0.21` は個人開発フェーズの更新履歴、`v1.2.0` 以降が一般公開向け **Public Edition** です。

---

## `v1.2.2`（2026-12-28 — 先行版 / Preview）

ABI・GUI レイアウト互換を 100% 維持したまま、全層でさらにバイナリサイズと CPU 負荷（L2 スヌープ・キャッシュライン書換え・ロック競合・スタック使用量）を削減した先行版アップデートです。

### 音質・静粛性のさらなる改善（既定値 ＆ 内部最適化）
- **既定 ＆ `極限静音` プリセットの ASIO SIMD を `SSE2-NT` へ更新**：CPU の L2 キャッシュへ音声データを滞留させずメモリへ直接書き込むことで、USB 転送時のキャッシュやり取り（L2 HITM スヌープ）を抑えた最静粛動作を既定にしました（全 x86-64 CPU 対応・音データ 100% ビットパーフェクト一致）。
  - ※ `v1.2.0` / `v1.2.1` から上書き更新する場合、保存済みの `SSE2` 設定は自動破壊されません。`SSE2-NT` へ切り替えるにはコントロールパネルで **「極限静音」を 1 回押し直す** か、`ASIO SIMD` を `SSE2-NT` に変更してください。
- **カーネル完了処理のさらなる軽量化 ＆ 省電力最適化**：USB 転送完了時の不要なイベント参照カウント操作と Spectre-V1 バリア（`lfence`）をゼロ化し、16 ms ごとに書き換わるキャッシュライン数も圧縮してカーネル本体をさらに縮小しました。
- **ASIO 再生ループの超軽量化 ＆ 共有メモリロック撤去**：ASIO ワーカースレッドの待機同期から共有メモリ上の `LOCK` 命令を排除し、冷たい設定更新処理とバッファ構造体をメインループ外へ分離してスタック使用量を大幅削減しました。

### コントロールパネル ＆ 互換性改善
- **SIMD 選択肢の表記を整理**：`SSE2-NT (推奨・直書)` / `SSE2 (通常)` へ統一し、ガイド説明と表記を完全一致させました。
- **カスタムプリセット互換保護**：`SimdMode` 未保存キーの既定フォールバックを `sse2-nt` へ更新しつつ、明示保存済みの `sse2` 設定はそのまま保持されます。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

- **`#1` 既定／`極限静音` `ASIO SIMD = SSE2-NT` 全層ロックステップ更新**：`driver/pacing_core.h`・`asio/mmcss_thread.h`・`asio/mmcss_thread.cpp`・`asio/nuddc_asio.cpp`・`ctl/ctl_core.cpp`・`gui/NuddcPanel.cs`（`CustomPresetStore.Load` 欠損キーフォールバック・プルダウン表記含む）・全テスト・ドキュメントを同期。
- **`#2` Hot-6 完了経路の `NotifyEvent` `ObRef`/`ObDeref` 撤去**（`driver/stream_engine.c`）：`NuddcOutUrbCompletion` / `NuddcFbUrbCompletion` / `NuddcFailStreamOnFbLossLockedCold` / `NuddcHandleOutDispatchFailCold` で `+1` 実行ピン保護下の `KeSetEvent` 直接呼び出しへ統一（`NuddcStreamLiveTuningCommitLocked` および Hybrid WASAPI `WaveRtEvents` の `ObRef`/`ObDeref` は厳格維持）。
- **`#3` `NuddcOutBoundsSpectreMask64`（`lfence 5 → 0`）**：`driver/pacing_core.h`（非ページ）＋`NuddcPrepareOutSlotLocked` へ 64-bit 無分岐マスクを導入し、32-bit `0x20000000U * 8U` ラップ境界も同時解消。
- **`#4` ダーティ・キャッシュライン圧縮**（`driver/driver.h` / `driver/stream_engine.c`）：`NUDDC_OUT_URB_SLOT.SubmitSp` を `+168 → +32`（CL0）へ移設し CL1/CL2 を定常 100% RO 化、`NUDDC_STREAM_ENGINE` のホット書換え変数を CL4 末尾〜CL6 前半へ集約し Per-session ゼロ初期化範囲を `[TotalFramesSent..PrerollFramesRemaining)`（124 B・34 フィールド）へ再構成（`C_ASSERT` 全検証）。
- **`#5` ASIO SHM-Lockless Dekker ＋ `SyncLiveTuningCold` 分離**（`asio/mmcss_thread.h` / `asio/mmcss_thread.cpp`）：`ShmStoreLoadFenceStackLocal`（x64 `__faststorefence()` / x86 スタック `_InterlockedOr`・0 `mfence`）・`ShmDekkerSetFlagLockless32`・`CalcAsioWaitTimeoutMs` を導入し、`InitRunLoopCold` / `SyncLiveTuningCold` / `DispatchPostRefillNotificationsCold` を `__declspec(noinline)` 分離、`m_liveTuning` / `m_asioTime` を専用 64 B キャッシュラインへ退避（`RunLoop` `/GS = 0`・x64 `XMM = 0`・`<lambda_2> = 0`・SHM Page 0 `LOCK = 0`）。

</details>

---

## `v1.2.1`（2026-12-28 — 先行版 / Preview）

ドライバのコードサイズやホットパスの軽さ（`v1.2.0` 比 `+0 B`）を維持したまま、再生中の静粛性・曲切替の滑らかさ・スリープ復帰や抜き差し時の安定性・GUI のエラー案内・インストーラの信頼性を引き上げた先行版アップデートです。

### 音質・再生の安定化（カーネル / ASIO / WASAPI）
- **ASIO 再生中の余計な割り込み負荷を軽減（Hybrid 版）**：ASIO 再生中に Windows 側が WASAPI を開こうとした際、重いバッファ確保やロック処理へ入る前に即座にブロックするよう改善。
- **曲切替・レート変更時の動作をより静粛＆滑らかに（ASIO）**：サンプリングレートが変わる曲間でもバッファ領域と実行コードのメモリ固定を無駄にやり直さない設計へ刷新し、システム全体への割り込み負荷をさらに削減。
- **クロック同期表示の正直化 ＆ スリープ復帰後の制限解除**：フィードバック信号が途切れた際に `Crystal Lock` 表示が張り付かないよう改善。スリープ復帰・USB 再接続時に一時的な制限モードへ固定され続ける不具合も解消。
- **CPU 割り当ての初期挙動をさらに自然に**：公開版標準の `auto（OS 任せ）` では音楽アプリや OS のコア設定へ一切干渉せず、手動でコア固定を指定した場合だけ起動直後から確実にピン留め。
- **スリープ復帰・USB 抜き差し・設定変更時の安定性向上**：再生中のライブ設定変更・停止タイミングの競合や、スリープ中・抜去時のハング／誤動作をまとめて解消。

### コントロールパネル ＆ CLI の改善
- **バージョン表示・エラー診断をより正直に**：稼働中ドライバと配布版のバージョン比較を数値で厳密化し、ドライバ異常（Code 52 など）や未応答時に誤って「稼働中」と表示されないよう修正。
- **音質モード切替時に CPU 固定設定を保持**：プリセットを切り替えても、手動設定した ASIO CPU コア指定が勝手に `auto` へ戻らないよう修正。
- **ライブモニターの再接続対応 ＆ 終了時クリーンアップ強化**：USB 抜き差し後にライブ表示が止まる不具合を解消し、ウィンドウ終了時のハンドル／フック解放を徹底。

### 導入・アンインストール・ランチャーのトラブル防止
- **導入エラーの原因が正しく伝わるよう改善**：ドライバ導入失敗時に誤って「再起動してください（Code 3010）」や「テスト署名が無効です」と誤案内されるケースを解消。アンインストール失敗時の実エラーも GUI に正しく表示。
- **アンインストール時のフォルダロックを回避**：削除処理中の作業フォルダ自己ロックを防ぎ、不要な再起動要求を削減。
- **記号入りパス・日本語環境・署名鍵管理の強化**：`[ ]` を含むフォルダでの動作改善、診断バッチ（`5_状態確認と診断.cmd`）の UTF-8 表示＆エラーコード対応、署名用秘密鍵の即時完全破棄を強化。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

- **カーネル ＆ WaveRT（`nuddc_drv.sys` / `nuddc_ks.sys`）**
  - `NuddcKsOpenWaveRtStream` で ASIO 占有時に早期 `STATUS_DEVICE_BUSY` を返却（Hot SpinLock・連続 WaveRT バッファ確保回避）。
  - `NuddcRoundShift64` を完全分岐レス化（43 B / 分岐 0 / `lfence` 0、符号付きオーバーフロー UB 根絶、定常フィードバック経路の動的 `lfence = 0`）。
  - `NuddcPacingClearCrystalLock` 統一、Contiguous FB の 4 連続空窓（64 ms）検知によるロッククリア、`D0Entry` / 再初期化時の `FbSparseFallbackLatched` 初期化。
  - `NuddcStreamLiveTuningCommitLocked` CAS へ `StreamState` / `RequestedPrerollMs` / `ClampedFlags` 検証を追加、WASAPI 停止時の `ActiveStreamOwner` 先行解放、URB 送信失敗時の偽完了カウント防止、`SUSPENDED` 中の明示的 `STOP` 遷移、抜去時クロックロック待機即離脱、`SetWritePacket` の `m_ResumeFailed` ガード。
  - バイナリサイズ維持：`nuddc_drv.sys` `.text = 30,521 B`（+0 B）、Hot-6 DPC `.pdata = 7,482 B`（+0 B・0 XMM / 0 `/GS` / 0 `div`）、`nuddc_ks.sys` `.text = 4,070 B`。
- **ASIO（`nuddc_asio64.dll` / `nuddc_asio32.dll`）**
  - `PersistentVaBuffer` を固定 192 KB `MEM_RESERVE` ＋単調差分 `MEM_COMMIT` へ刷新、`PersistentObjectAndCodePin` で曲間 `.text`/`this` の `VirtualLock` を保持（切断時・解放時のリークおよび `GetLastError()` 上書きを修正）。
  - 明示的 CPU 指定時のみ `CreateThread(CREATE_SUSPENDED)` → `ResumeThread` 前に事前アフィニティ適用（既定 `auto` は起動時 syscall 0）。
  - `ResumeThread` 前の `m_running` 公開、レイテンシ通知スレッドの世代管理 CAS・優先バッファ世代スナップショット、`PanelWatcher` キー削除時の `HKEY` リーク修正、`DllRelease` 下限飽和 CAS、`Scalar` 無音充填の純整数化、`ReadInterpolatedPosition` のオーバーフロー安全化。
- **GUI / CLI（`NuddcPanel.exe` / `nuddc-ctl.exe`）**
  - `IsNewerDriverVersion`（`Version.TryParse` 数値比較）＆ INF `DriverVer` 厳密一致、`BuildLivePresetRequest` による `--asio-cpu` 保護、`compat` 表記統一、64-bit 数値厳格パース、トランザクショナル `ParseTuneArgs`、`REG_EXPAND_SZ` 展開。
  - GUI 側 `[FAILED]` 抽出・`HasNon52ProblemCode()`・`OnLiveTimerTick` 再接続復帰・`TelemetryLeaseHandle` / `HwndSource` / `SessionEnding` クリーンアップ・破損レジストリ型ガード。
- **スクリプト ＆ ビルド（`scripts\*` / `*.cmd` / `build_public.ps1`）**
  - `install_or_switch.ps1` の親 PnP 先行検証・Code 52 限定注記・証明書登録前ファイル検証、`uninstall.ps1` の `TEMP` CWD 退避、`[IO.Directory]::CreateDirectory` / `-LiteralPath` / `System32\pnputil.exe`・`fltmc.exe` フルパス化、`build_public.ps1` の `-DeleteKey` CNG 秘密鍵破棄・`/p` 伏字・`win64.zip` への `CHANGELOG.md` 同梱。
- **検証ゲート**：CTest `92/92 PASS`（5 回反復 `30/30`）・`NuddcPanel --self-test` PASS・`InfVerif` `6/6 VALID`・`ApiValidator` `2/2 Universal`・`Inf2Cat` `3/3 PASS`・静的 CRT / `CET compatible` / パス漏洩 0。

</details>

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
