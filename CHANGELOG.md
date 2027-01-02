# Changelog / パッチノート（`v1.0.0.0` → `v1.2.9`）

WATERFALL NU-DDC（XMOS XU208 / `USB\VID_20B1&PID_3066`）向け非公式・個人制作 Windows 10/11 x64 カスタム USB Audio 2.0 ドライバの、初期スクラッチ開発（`v1.0.0.0`）から公開版（`v1.2.9`）までの全更新履歴です。  
USB Audio Class 2.0（UAC2）標準仕様に基づく独自実装（GNU GPL v3.0）であり、XMOS / Thesycon / JLsounds 製ドライバのコードやバイナリは一切含みません。

> `v1.0.0.0` 〜 `v1.1.0.21` は個人開発フェーズの更新履歴、`v1.2.0` 以降が一般公開向け **Public Edition** です。

---

## `v1.2.9`（2027-01-02 — 先行版 / Preview）

常時 100% ビットパーフェクト再生と従来の設定互換を維持したまま、**ASIO 再生中の 1 Hz レジストリ監視撤廃・カーネル再生／WASAPI／クロック補正ホットパスのさらなる極小化・タイミング同期の厳密原子化・専用コア自動追従強化** による音質・静粛性面の改善と、**スリープ復帰・USB 異常復旧・WASAPI／ASIO 競合解消・導入スクリプト安全化・汎用 PC 向け CPU / USB 診断強化・GUI カスタム設定保護** を行った先行版アップデートです。

### 音質・静粛性への寄与
- **ASIO 再生中の 1 Hz レジストリ監視を完全撤廃（64-bit / 32-bit 両対応）**：再生中にリアルタイムスレッドが毎秒レジストリを読みに行っていた処理を廃止し、イベント駆動の低優先度監視へ移行しました。定常再生中の不要なシステムコールや定期ウェイクを **0 回** にし、ASIO 再生ループ自体もさらに軽量化しています（常駐ページ増加 0）。
- **カーネルの再生・WASAPI・クロック補正ホットパスを徹底整理 ＆ 不要バリアを撤去**：
  - 毎回の USB 送受信で参照していた不要なコールド領域・データ参照・余計な CPU バリア命令（`lfence`）を撤去し、フィードバック補正（62.5 Hz）の中央値計算も分岐なしインライン化して定常時の外部ページ呼び出しを **0** にしました。
  - WASAPI 定常再生時の位置公開を必要最小限の 5 項目へスリム化して専用ページ（Page 2）へ集約し、親ドライバのホット領域（Pages 0..2）全域で **XMM 0・`lfence` 0・除算 0** を達成しました。
- **再生位置・時刻の同期を厳密原子化 ＆ ライブ設定反映の同期を強化**：カーネル側の 5 項目同期をロック区間外での事前計算＋単一 Seqlock へ統一し、ASIO 側のライブ設定反映時にも共有メモリをロックしない軽量なメモリ同期を追加して読み取りズレを防ぎます。
- **専用コア隔離＋制御コア分離アプリへの自動追従を強化**：再生ソフト側で「音声用専用コア＋制御コア」の 2 コア分離（`ProcessDefaultCpuSets`）をしている環境でも、ASIO 再生スレッドが単一の専用コアへ自動追従できるよう対応しました（通常 PC 環境では従来どおり `auto` で追加負荷ゼロ）。

### バグ修正 ＆ 安定性・使いやすさの改善
- **スリープ復帰・USB 異常・フィードバック欠落からの復旧力を大幅強化**：初期化およびスリープ復帰時の UAC2 制御転送エラー（ショート転送・タイムアウト・復帰後劣化）の検出とリトライを強化。ライブ設定変更時の USB フレーム番号巻き戻し（`BAD_START_FRAME`）や状態遷移競合、フィードバック片側欠落の自動補充、転送間隔（1〜16 ms）に応じた 128 ms 以上の連続エラー耐性、非同期エラー後の全入口自動クリーンアップと WASAPI／ASIO クロスオーナー隔離を実装しました。
- **WASAPI プリロール保護 ＆ ASIO 待機設定汚染・レイテンシ通知競合を解消**：WASAPI 再生開始直後の短バッファ環境での音切れ防止、WASAPI 再生中に裏で待機している ASIO 設定キャッシュが WASAPI の自動制限で汚染される不具合の修正、切替直後の `ERROR_BUSY` 再試行時の再プライム、DAW 向け非同期レイテンシ変更通知が稀に落ちる競合を修正しました。
- **導入・切替・アンインストールスクリプトの衝突解消と安全ロールバックを強化**：過去バージョンの同一 INF バインド衝突を自動検出・解消し、失敗時もカスタムドライバを安全に元の状態へ戻すロールバック保護（他社製ドライバ非接触）と、切断済みの古い KS ゴーストデバイスのみの安全掃除を追加しました。
- **CLI（`nuddc-ctl.exe`）の汎用 PC 向け CPU / USB コントローラ診断を強化**：Intel / AMD / ASMedia / Renesas など汎用 PC の xHCI ホストコントローラの実 IRQ 割り当て（または稼働中 DPC コア）を動的に検出し、ASIO 再生スレッドが OS CPU #0 や USB 処理コアと衝突している場合のみ正確に `[WARN]` 案内するよう改善しました（1〜2 コア環境・停止中・未固定時の誤警告なし、64 コア超環境・省電力コア除外対応）。
- **コントロールパネル（`NuddcPanel.exe`）のカスタムプリセット保護 ＆ エラー案内を改善**：カスタムプリセット保存時に開始マージン（`--margin`）が `6 ms` へ強制上書きされていた不具合と、標準プリセット切替時に保存済みカスタム設定が意図せず上書きされる不具合を修正。あわせて旧ドライバ環境でのライブ監視タイムアウト時静音復帰漏れや切替時の再起動案内表示も改善しました（常駐タイマー 0 維持）。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

#### 1. Stages 3–5 汎用適合移植 12 項目（カーネル高速化・安定性・導入スクリプト・ASIO/CLI 診断）

公開汎用環境版（WDF/USBDI）へ安全に移植可能な Stages 3–5 の 12 項目を音質悪化ゼロで適合移植しました（`driver_ks/*` 変更なし・特定ハードウェア決め打ち記述なし）。

- **Stage 3 カーネル＆導入スクリプト 6 項目（`TA-T1-1`〜`TA-T1-6`）**：
  - **`TA-T1-1`（`driver/stream_logic.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：`NuddcStreamLiveTuningCommitLocked` へ `StreamState` CAS 一致検証（`NuddcLiveTuningCasStateMatches`）を追加し、`NuddcStreamStartPrepOutBatchLocked` で `NuddcClampTuningToPoolCeiling` によるプール上限クランプ（`INFRA_BLK16` 時の `NUDDC_CLAMP_PACING_MODE` 統一付与＋クランプ発生時の `ShmUrbMetaDirty = 1U` 同期込み）を保証。
  - **`TA-T1-2`（`driver/driver.{h,c}`, `driver/ks_bus.c`, `driver/shm_ring.c`, `driver/ioctl.c`, `tests/test_pacing.cpp`）**：非ページ `.text` 配置の `NuddcCleanupAsyncErrorIfStaleLocked` を `NuddcEvtErrorCleanupWorkItem` および全 6 PASSIVE 入口（`ks_bus.c` Open/Attach/Start＋`KsChildConnected`、`shm_ring.c` Open、`ioctl.c` SetFormat/Start）の `BUSY` 判定より前へ配置（`MarkErrorState=TRUE` 維持・ドレイン後 HW/D0 再確認）。
  - **`TA-T1-3`（`driver/pacing_core.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：0-DIV `NuddcCalcMaxConsecOutErrors`（`128U >> poolIdx`・下限 `>= 8U`・全 URB 長で `>= 128 ms` 耐性）を `NuddcClassifyOutErrorLockedCold` へ適用（`PoolMaxUrbMs` クランプ、`IsFatalIo`/`LowStack`/`IsBadStart`・4 連続 ASAP 切替を維持）。
  - **`TA-T1-4`（`driver/driver.h`, `driver/ks_bus.c`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：`RUNNING` 定常 WASAPI 向けに 5 項目動的 Seqlock（`NuddcKsPublishPosSnapDynamicLocked`・事前ロード＋ラップ安全符号なし `Seq`・奇数窓内 `DevCtx->Ks` ロード 0）を導入し、`.text$04wasapi1` / `.text$05wasapi2` を Page 2（`[0x3000, 0x4000)`）へ集約（非 `RUNNING`・エラー経路は従来の 14 項目フル `NuddcKsPublishPosSnapLocked` を維持、`NuddcKsSetWritePacket` に `__declspec(spectre(nomitigation))` を付与し Pages 0..2 全域 0 `lfence`）。
  - **`TA-T1-5`（`scripts/_nuddc_public_common.ps1`, `scripts/install_or_switch.ps1`, `scripts/uninstall.ps1`）**：非存在 `NUDDC_ENUM\VID_20B1*` ゴーストのみ 3 重ガードで除去する `Remove-NuddcPublicDisconnectedStaleKsPhantoms` を導入し、ロールバック／削除／切替時の `-NoUninstall` KS INF パージ直前へ配置（`nuddc_ks.inf` への `/uninstall` は厳禁）。
  - **`TA-T1-6`（`scripts/_nuddc_public_common.ps1`, `scripts/install_or_switch.ps1`, `gui/NuddcPanel.cs`）**：`Clear-NuddcPublicSameInfBoundCollision` に `ParentRebootRequired` 分離と `oem*.inf` 事後再スキャン（`RemainingCollisions` / `CollisionCleared`）を追加し、`install_or_switch.ps1` で親 3010／未解消時にステージング前で早期離脱（GUI エラー案内 `returned RebootRequired` 連動、ロールバック保護 `$parentCollisionRebootRequired` 維持）。
- **Stage 4 カーネル ホットパス最適化 4 項目（`TA-T2-1`〜`TA-T2-4`）**：
  - **`TA-T2-1`（`driver/stream_engine.c`）**：`NuddcOutUrbCompletion` の `QueryBusTime` 条件を `(isBadStart || ExplicitFrameSeeded == 0U) && StartMode == EXPLICIT_FRAME && HasBusInterface` へ並び替え、定常時のコールド `DevCtx+0xD8` ロードを 0 化。
  - **`TA-T2-2`（`driver/stream_logic.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：6 スロット分岐なし `SafeRead`（`NuddcComputeSafeReadAdvance` / `NuddcAdvanceSafeReadLocked`）と 5-tuple 事前ロードを奇数 `TimingSeq` の外へ移動し、`NuddcPublishAsio5TupleTimingSeq` で奇数窓内 0 コール・0 `Engine`/`ZcLine` ロード化（volatile `CompletedQpcTicks` と Dekker `KeMemoryBarrier()` を維持）。
  - **`TA-T2-3`（`driver/driver.h`, `driver/pacing_core.h`, `driver/stream_engine.{h,c}`, `driver/driver.c`, `tests/test_pacing.cpp`）**：`NUDDC_STREAM_ENGINE` CL6 `+423`（`C_ASSERT == 423`、`PostrollUrbMs` を CL8 パッド `+526` へ移設し構造体 `+0 B`）に `EffectiveOutPoolIdx` をキャッシュし、単一非ページコールド `NuddcRefreshEngineDerivedFlagsLocked` で全 8 書込／クランプ／リセット箇所＋リース 2 箇所を同期。`NuddcPrepareOutSlotLocked` の `bsr` / `lfence` / `.rdata` 参照をすべて 0 化。
  - **`TA-T2-4`（`driver/pacing_core.h`, `tests/test_pacing.cpp`）**：`NuddcPacingColdPath` / `NuddcPacingOnLargeDevCold` をコールド非ページ `.text`（Release `/Os`）へ外出し、`.text$03hot` の `NuddcPacingUpdateFeedbackEx` を 0 `lfence` 化（Q16.48 224 B ビット完全一致を単体テストで検証）。
- **Stage 5 共通 ASIO / CLI 2 項目（`CU-T1-1`・`CU-T1-2`）**：
  - **`CU-T1-1`（`asio/mmcss_thread.cpp`, `tests/test_asio_core.cpp`）**：`MmcssAudioThread::SyncLiveTuningCold` の `Producer.NotifyThreshold` Release 書込直後に `ShmStoreLoadFenceStackLocal()` を追加（Page 0 `+0 B`、0 SHM `LOCK`、0 `mfence`）。
  - **`CU-T1-2`（`ctl/ctl_core.{h,cpp}`, `ctl/main.cpp`, `tests/test_ctl_core.cpp`）**：`ClassifyLiveAsioCpuDiag` / `EvaluateCpuTopologyDiag` に動的 `expectedDpcCore` を導入し、OS CPU #0 および実 xHCI DPC コアとの衝突を `[WARN]` 検出（汎用 PC 適合として既定未固定時は `NUDDC_CPU_UNCHANGED` で CPU #1 誤警告を防止し、Intel/AMD/ASMedia/Renesas 等すべての PCI xHCI コントローラの `Interrupt Management\Affinity Policy`［上位グループビット付きマルチグループマスク除外］または実行中 `stats.LastDpcCpuCore` から動的解決、`expectedDpcCore == 0U`／未固定時の `#0/#0`・`#4294967295` 表記修正・3-CPU 時の有効 `preferCpu` 選択、公開版既定 `auto`・2-CPU 構成での誤警告なし、Pure 7-bit ASCII）。
- **レッドチーム監査に基づく追加堅牢化（カーネル・CLI・スクリプト・GUI・ビルド）**：
  - **カーネル（`driver/driver.{h,c}`, `driver/ks_bus.c`, `driver/shm_ring.c`, `driver/ioctl.c`, `driver/stream_engine.c`, `driver/pacing_core.h`, `tests/test_pacing.cpp`）**：`NuddcCleanupAsyncErrorIfStaleLocked` に `RequireD0` 引数を導入して Open/Attach/WorkItem 経路での不要な D3 拒否を防止（SetFormat/Start のみ `RequireD0=TRUE` 維持）、`NuddcStreamStartSeedFramesLocked` の FB 起動前へプール上限クランプ＋派生フラグ同期を前倒し、さらに `NuddcMedian3U32` を分岐なし `NUDDC_FORCEINLINE`（`max(min(a,b), min(max(a,b), c))`）化して 62.5 Hz 定常 FB DPC での Page 3 コールド呼出および `/Qspectre` `lfence` を完全撤去。
  - **CLI 診断（`ctl/ctl_core.{h,cpp}`, `ctl/main.cpp`, `tests/test_ctl_core.cpp`）**：汎用 PC 向け CPU/xHCI 診断 10 項目を改善（停止中 `LastDpcCpuCore` による誤警告防止、1/2-CPU 環境での `ASIO Runtime` と `CPU Topology` の不整合解消、`Worker=pending` の誤 `[WARN]` 解消、`StackBuf<512>/<768>` 拡張＋連続 parked 範囲集約、マルチグループ（>64 CPU）時の範囲外明示ターゲット検出＆表示改善、推奨コア選択の unparked P-Core 化、`GetSystemCpuSetInformation` サイズ境界防御）。
  - **スクリプト＆GUI（`scripts/_nuddc_public_common.ps1`, `scripts/install_or_switch.ps1`, `gui/NuddcPanel.cs`）**：同一 INF 衝突解放前のカスタムドライバ限定ロールバック一時バックアップ（`Backup-NuddcPublicCustomDriverStoreForRollback`、他社 OEM 非接触）および失敗時逆方向衝突解除（`Clear-NuddcPublicRollbackReverseCollision`、新 `oem*.inf` 採番許容）、非親 `3010`＋衝突解消済み時の継続処理、ステージング前の未バインド／ゴースト衝突再点検（`Find-NuddcPublicSameInfCollisions`）、ゴースト `InfPath` のクラスレジストリフォールバック、GUI `FormatFriendlySwitchError` 判定厳格化＋再起動案内・自己テスト拡充。
  - **ビルド衛生（`asio/CMakeLists.txt`, `ctl/CMakeLists.txt`）**：CMake VS ジェネレータによる `%_PDB%` 二重エスケープを解消（`/PDBALTPATH:${NUDDC_ASIO_OUTPUT_NAME}.pdb` / `nuddc-ctl.pdb`）し、`dumpbin` / デバッガでの自動 PDB シンボル解決を正常化。
- **Stages 3–5 検証済み QA ＆ 実バイナリ `dumpbin` メトリクス**：
  - `nuddc_drv.sys`：`.text = 0x7AC0`（8 pg ≤ 8, 余白 `1,344 B`）、`PAGE = 0x8F90`（9 pg ≤ 9, 余白 `112 B`）、**Hot-6 終端 `0x2D89`**（`< 0x3000`, 2 pg, `NuddcOutUrbCompletion` スタック **`0x170` [368 B, -56 B]**）、`.text$03hot`（`NuddcPacingUpdateFeedbackEx` `0x2DB8..0x316E`・`NuddcMedian3U32` 分岐なしインライン化・定常 FB 0 Page 3 呼出・0 `lfence`）、`.text$04wasapi1`＋`.text$05wasapi2`（`0x3280..0x3942`）**Page 2 内完結**、**Pages 0..2 全域 0 XMM・0 `lfence`・0 CRT・0 `/GS`・0 `div`・0 `bsr`**、全 `.text` 0 XMM・0 CRT・0 `FNODOBFM`・0 DISPATCH `.text->PAGE`、`NuddcCleanupAsyncErrorIfStaleLocked` `.text` 配置（`0x3B10..0x3BDD`）、`NuddcPrepareOutSlotLocked` 0 `bsr`/0 `.rdata`/奇数窓 0 コール、`Volatile = 0`。
  - `nuddc_ks.sys`：`driver_ks/*` 差分 0 行、`.text = 0x7BE`（1 pg, `+0 B`, 0 XMM / 0 `memset`）。
  - `nuddc_asio64.dll`（静的 CRT `/MT`）：`.text = 0x17F90`（`+0 B`, 24 pg）、Locked PE = `38 pg`（`+0 pg`）、Page 0 `+0 B`、0 SHM `LOCK`、0 `mfence`、RSDS `nuddc_asio64.pdb`（0 `%%%`・自動シンボル解決）、`SyncLiveTuningCold` スタック局所 `lock or [rsp], 0` 確認。
  - `nuddc_asio32.dll`（静的 CRT `/MT`）：`.text = 0x16FFC`（`+16 B`, 23 pg）、Locked PE = `33 pg`（`+0 pg`）、Page 0 `+0 B`、0 SHM `LOCK`、0 `mfence`、RSDS `nuddc_asio32.pdb`（0 `%%%`・自動シンボル解決）、`SyncLiveTuningCold` スタック局所 `lock or [eax], ecx` 確認。
  - `nuddc-ctl.exe`（静的 CRT `/MT`）：`.text = 0x21890`（34 pg、汎用 xHCI IRQ Affinity 解決＋CPU トポロジ診断強化、静的 CRT 依存 0、`CET` 有効、`Volatile = 0`）。
  - **全ゲート PASS**：Release/Debug x64・x86 0E/0W、WDK PREfast 12/12 TU 欠陥 0、ユーザー空間本番 8/8 TU MSVC `/analyze /analyze:external- /WX` 欠陥 0、`InfVerif /v /w` & `/v /u` 6/6 VALID、`ApiValidator` 2/2 Universal、CTest x64 Release/Debug ＆ x86 Release 全 6 スイート **148/148 PASS**（`test_pacing` 61/61・`test_asio_core` 53/53・`test_ctl_core` 19/19）、`NuddcPanel.exe` `--self-test` 全 PASS、PS1 全 5 ファイル AST エラー 0 ＆ `TA-T1-5`/`TA-T1-6`/逆方向ロールバック衝突解除単体テスト全 PASS。

#### 2. 音質・同期精度・安定性の改善（`S-2` / `A-4` / `B-2` 移植 ＆ `B-4` / `B-5` 実装済み確認）
- **`S-2`（カーネル `TimingSeq` Seqlock 原子ブラケット化 — `include/nuddc_abi.h`, `driver/stream_engine.c`, `driver/shm_ring.c`）**：`NuddcPrepareOutSlotLocked` で `TimingSeq` の奇数化を `SubmittedFrameIndex` / `XrunCount` / `ReadFrameIndex` 書込より前へ移動し、`completedFrames == 0U`（キュー拡張時）を含め 5 項目すべてを Seqlock で完全原子化。コールド退職・失敗・フォールバック・開始ロールバック経路を 4 レジスタ引数の `NuddcPublishAsioSafeReadAndTimingSeqLockedCold` へ全件統合し、`NuddcShmResetRingIndices` の 5 項目リセットも単一 `TimingSeq` 内へ統一。
- **`A-4`（ASIO 2-bit 分離 `ProcessDefaultCpuSets` 自動追従 — `asio/mmcss_thread.{h,cpp}`, `tests/test_asio_core.cpp`）**：専用 RT コア＋制御コア（`ProcessDefaultCpuSets`）の 2-bit 分離構成を持つ再生アプリでも、単一専用 RT コアへ自動追従して制御コア汚染および `NoMmcssDedicatedCore` Guard #2 失敗を防止（`GetProcessDefaultCpuSets` は `ResolveKernel32Proc` による遅延動的解決で新規静的インポート 0、`SYSTEM_CPU_SET_INFORMATION` サイズ境界防御付き、単一コア固定アプリでは追加 syscall 0、通常マルチコア環境では既定 `auto` を完全維持）。
- **`B-2`（WASAPI WaveRT `NuddcKsIsPacketModeLocked` 安全側 `2U` 返し — `driver/driver.h`, `driver/stream_logic.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：初回 `SetWritePacket` 到達前でも `NotificationCount >= 2` なら安全側 `2U`（`< 20 ms` の Shared 経路で 20 ms プリロール飢餓を防止）を返すよう強化。公開版固有の `NuddcKernelResolveWasapiEffPacketMode`（`NuddcResolveWasapiEffPacketModeV2` で `2U` を `< 20 ms` 判定へ整合・凍結 `pacing_core.h` 0 行変更）および `NuddcPrepareOutSlotLocked` のプリロール中断条件（確定 `SetWritePacket` の `== 1U` 限定で `>= 20 ms` 排他イベントのプリロールを保護）も併せて整合。
- **`B-4` / `B-5`（公開版実装済み確認）**：`B-4`（`externalRunningFlag` による `ResumeThread` 前 `m_running=true` 公開＋単体テスト `AuditFixes_ExternalRunningFlagStartupRaceAndQpcEdgeCases`）および `B-5`（`DetectMatchingPreset` 停止時 352.8/384 kHz `Urb=8, K=4..6` の `ultra-quiet` 一致＋`--self-test`）はいずれも公開版に実装済みであることを確認。

#### 3. ゼロ劣化オーディオ堅牢化バグ修正 11 件（`H-1`〜`H-4`・`M-1`〜`M-4`・`M-6`〜`M-8`／`M-5` 意図的見送り）

定常再生パスおよび常駐 PE ページ数（Locked PE `+0 pg`）を一切悪化させずに、ASIO・カーネル・GUI に残存していた 11 件の不具合を修正しました（凍結 `driver/pacing_core.h`・`include/`・`driver_ks/`・`ctl/` すべて差分 0 行）。

- **`H-1`（ASIO RT 1 Hz `RegGetValueW` ポーリング撤廃 → コールドイベント駆動監視 — `asio/mmcss_thread.{h,cpp}`, `asio/nuddc_asio.{h,cpp}`, `tests/test_asio_core.cpp`）**：`MmcssAudioThread::RunLoop`（`.text$01hot`）および RT 経路から 1 Hz `GetTickCount64()` / `RegGetValueW` ポーリングと `ActiveTuningGen` 連動チェックを完全撤去し、定常再生中の RT レジストリ syscall・周期ウェイクを **0** 化（`RunLoop` 縮小：x64 `-48 B / -9 命令`、x86 `-64 B / -13 命令`）。`PanelWatcherThreadProc` へ `RegNotifyChangeKeyValue` 監視を統合（`CREATE_SUSPENDED` → `THREAD_PRIORITY_BELOW_NORMAL` → `ResumeThread`、`m_lc.hPanelWatcherArmedEvent` 所有・`armRegNotify()` 後かつ `SetEvent` 前の初期チェック、5,000 ms 周期ウェイク撤廃で `INFINITE`／120 秒グレース待機、`m_playbackWatchActive` / `m_panelProcessActive` の `seq_cst` Dekker 同期＋再入 `stop()` の `lifecycleLock` 保護、新規静的 DLL インポート 0・アイドルスレッド 0）。
- **`H-2`（カーネル `NuddcCtrlInitDevice` EP0 エラー検出・リトライ・復帰保護 — `driver/driver.{h,c}`, `driver/stream_logic.h`, `driver/uac2_ctrl.{h,c}`, `tests/test_pacing.cpp`）**：CX `GET_CUR`/`SET_CUR` を `ClockSelectorControls & 0x03U` でゲートし、ショート転送（CX / FU Mute `xfer != 1U`・FU Volume `xfer != 2U`）を `STATUS_DEVICE_DATA_ERROR` 記録、`STATUS_IO_TIMEOUT` 時は即短絡中断する `NuddcCtrlInitTransferChecked` / `NuddcResolveCtrlInitStatus` を導入。初回 `PrepareHardware` の検証済みベースラインを `InitBaselineMask`（構造体 `+0 B`）へ保持し、`D0Entry` スリープ復帰（`IsResume == TRUE`）時はベースライン非上書きのまま共有 `NuddcCtrlInitDeviceWithRetry` でリトライ・劣化検出を統一。
- **`H-3`（カーネル Explicit `StartFrame` 逆戻り巻き戻し ＆ `BAD_START_FRAME` 防止 — `driver/stream_logic.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：`Slot->UrbMsInFlight` を `SpinLock` 下で記録し、ライブチューニング確定時の無条件 `OutFrameEverSeeded = 0U` クリアを撤去（純 ASAP かつインフライト Explicit 0 のみクリア）。再シードを `NuddcCalcReseedOutStartFrame` へ統一して既存インフライト末端より過去への巻き戻し・`USBD_STATUS_BAD_START_FRAME` を防止し、キュー拡張 `NuddcTryExpandOutSlotLockedCold` へ `FORCE_ASAP | HAS_BUS_FRM` を伝播。
- **`H-4`（待機中 ASIO SHM の WASAPI クランプ汚染防止 ＆ `ERROR_BUSY` 再プライム — `driver/stream_logic.h`, `driver/stream_engine.{h,c}`, `asio/nuddc_asio.{h,cpp}`, `tests/test_pacing.cpp`, `tests/test_asio_core.cpp`）**：カーネル側で `SpinLock` 下取得の `AsioShmRateHz` を使い、WASAPI／プール上限クランプ前に独立算出した `asioClamped` を `NuddcResolveShmTuningPublishValues` で単一原子公開して待機中 ASIO SHM の汚染を防止。ASIO 側も `start()` の SHM 同期を `SyncCachedTuningFromStats(rateHz, true, ...)` へ統一し、`IOCTL_NUDDC_START` の `ERROR_BUSY` リトライを `StartKernelStreamWithBusyReprimeCore` へ置換（毎回 `ResetEvent(m_lc.hNotifyEvent)`＋待機中チューニング拡張時の `(urbMs, queueCount, batchMult, reqSimd)`・リング・`NotifyThreshold`・`WriteFrameIndex`・Buffer B 完全再プライム）。
- **`M-1`（カーネル 1 スロット FB `BAD_START_FRAME` 振動 ＆ ピア補充収束 — `driver/driver.h`, `driver/stream_logic.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：`NUDDC_FB_URB_SLOT` 既存パディングから `ReplenishFailCount` を切り出し（128 B 維持・定常 CL1 非接触）、`NuddcResolveFbSingleSlotPolicy`・`NuddcTryReplenishPeerFbSlotLockedCold`・`BOOLEAN NuddcDispatchReplenishedFbCold` を実装。`.text$02hot` `NuddcFbUrbCompletion` で片側欠落を検知してコールド補充し、`TotalActiveUrbCount >= 2L` 不変条件を維持しつつ `IsReplenish`／連続エラー時の飽和上限で永久補充ループを防止。
- **`M-2`（カーネル KA-2 対称 WASAPI `StreamFaulted` ラッチ ＆ クロスオーナー隔離 — `driver/driver.h`, `driver/stream_logic.h`, `driver/stream_engine.c`, `driver/ks_bus.c`, `tests/test_pacing.cpp`）**：`NUDDC_KS_POS_SNAPSHOT`（64 B 維持）と `NUDDC_KS_STATE`（`+0 B`）へ `StreamFaulted` を追加し、非同期エラー時の `NuddcShouldLatchWasapiFaultOnError` で WASAPI 障害をラッチ（ASIO 側復旧で消えず、`NuddcKsGetPosition` の `StreamError` 報告と `NuddcKsValidateAndPackWritePacket` の `STATUS_DEVICE_NOT_CONNECTED` 拒否へ反映）。`PAUSE` 時の `NUDDC_KS_RESET_CLEAR_FAULT` は `StreamFaulted != 0U` 限定で解除＆`PosSnap` 公開（健全 `PAUSE` での `PosSnap.Seq` 増加 0、`nuddc_ks.sys` 0 行変更）。
- **`M-3`（カーネル `FailStopAndDrain` の WaveRT / ASIO 早期起床防止 — `driver/stream_logic.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：`NuddcStreamStopAndDrainInternal` の 5 個の `BOOLEAN` 引数を 1 個の `uint32_t StopFlags`（`NUDDC_STOP_FLAG_*`）へ集約し、`FailStopAndDrain` に `NUDDC_STOP_FLAG_SUPPRESS_WAKE` を付与して `NuddcShouldSignalAsioOnStopEx` / `NuddcShouldSignalWaveRtOnStopEx` で Step 9 の不要な早期イベント起床を抑止。
- **`M-4`（ASIO 非同期レイテンシ変更通知 Dekker 同期の `seq_cst` 厳格化 — `asio/nuddc_asio.cpp`, `tests/test_asio_core.cpp`）**：`LaunchAsyncLatenciesChangedNotifier()` / `LatencyNotifierThreadProc()` 間の `m_latencyNotifyPending` / `m_latencyNotifyInFlightGen` Store-Load Dekker ハンドシェイクを `std::memory_order_seq_cst` へ引き上げ、通知取りこぼし競合を根絶（2 スレッド 60,000 回ストレス検証済）。
- **`M-6`（GUI カスタムプリセット `--margin 6` ハードコード撤廃 — `gui/NuddcPanel.cs`）**：`TuningSnapshot` / `CustomPresetData` / `CustomPresetStore` へ `StartMarginFrames`（既定 `-1`）を追加し、`ParseTuningSection` で `(margin N ms)` を解析、`ToTuneArgs()` で `-1` 時は `--margin` を省略。`MatchesTuning` / `DetectMatchingPreset` でもマージン一致（`ultra-quiet`/`balanced`/`compat`=`6`、`low-latency`=`3`）を厳密判定。
- **`M-7`（GUI 標準プリセット切替時の保存済みカスタム設定上書き保護 — `gui/NuddcPanel.cs`）**：`CustomPresetStore.GetBuiltInRecommendedBuffer()` を追加し、`ShouldAutoSaveBeforeBuiltInSwitch()` で `PrerollMs < 0` 保護・正規 `48000 Hz` 基準での `existingSaved` 判定・推奨バッファ一致確認を実施し、保存済みカスタムプリセットの誤上書き消失を防止。
- **`M-8`（GUI 旧版 pre-`0x807` ドライバでのライブ監視タイムアウト時静音復帰漏れ修正 — `gui/NuddcPanel.cs`）**：`HandleLivePollFailure()` で旧版 pre-`0x807` ドライバのポーリング失敗・タイムアウト時も `StopLiveMonitoring(true, finishAutoStop)` 経由で非同期 `tune --telem 0` 静音復帰を確実に実行（`finishAutoStop` 先頭に `if (_closing) { return; }` ガード追加、現行 `IOCTL 0x807` `TelemetryLease` 経路はプロセス起動 0 維持）。
- **`M-5`（意図的見送り / 非修正 — `m_doubleBufNeedsZero` 安全ガード維持）**：再入 `stop()` 後の ASIO Buffer B 事前充填（プリフィル）変更案は、事前充填しない ASIO ホストで前回セッションの残留 0 dBFS 音声や `stop()` 後 `bufferSwitch(1)` 書込と新規プリフィルを区別できず最大 8,192 フレーム（185.8 ms）の残留音声バーストまたはデータ競合リスクを生むため意図的に見送り、既存の `m_doubleBufNeedsZero` 安全ガードを無変更（差分 0 行）で維持。
- **検証済み QA ＆ 実バイナリ `dumpbin` メトリクス（`75921e5` 対比）**：
  - `nuddc_drv.sys`：`.text = 0x07700`（8 pg ≤ 8, `+704 B`）、`PAGE = 0x08F40`（9 pg ≤ 9, `+304 B`, SpinLock/RaiseIrql `0`）、**Hot-6 終端 `0x2D9C`**（`< 0x3000`, 2 pg, `NuddcOutUrbCompletion` スタック `0x1A8` [424 B], 0 `lfence` / 0 `div` / 0 `/GS` / 0 XMM）、`.text` 全域 **0 XMM/YMM/ZMM**・**0 CRT `memcpy`/`memset`/`__cpu_features_init`**・**0 `FNODOBFM`**（`.sys`/`.pdb`）。
  - `nuddc_ks.sys`：`.text = 0x007BE`（**`+0 B`**）、`.rdata = 0x00F34`（**`+0 B`**）、0 XMM / 0 `memset`。
  - `nuddc_asio64.dll`：`.text = 0x17F90`（24 pg ≤ 24, `+336 B`, 余白 `112 B`）、`.rdata = 0x0B8F4`（`+0 B`）、`.data = 0x01C10`（`+0 B`）、**Locked PE = 38 pg（`+0 pg`）**、**`RunLoop` = `1,024 B / 241 命令`（`-48 B / -9 命令`）**、`outputReady` `gs:[48h]` インライン、`ReadInterpolatedPositionInto` 0 XMM / 0 STLF、Page 0 0 hot `lfence`・0 `RegGetValueW`/`GetTickCount64`、`std::_Atomic_* = 0`、新規静的 DLL インポート **0**。
  - `nuddc_asio32.dll`：`.text = 0x16FEC`（23 pg ≤ 23, `+208 B`, 余白 `20 B`）、`.rdata = 0x07588`（`+0 B`）、`.data = 0x01300`（`+0 B`）、**Locked PE = 33 pg（`+0 pg`）**、**`RunLoop` = `1,296 B / 390 命令`（`-64 B / -13 命令`）**、`outputReady` `fs:[24h]` インライン、Page 0 0 hot `lfence`・0 `RegGetValueW`/`GetTickCount64`、新規静的 DLL インポート **0**。
  - **QA ゲート全通過**：`build_public.ps1 -Clean` 0E/0W（`InfVerif` 6/6 VALID、`ApiValidator` 2/2 Universal、静的 CRT 3/3、VersionInfo `1.2.9.0`・パス漏洩 0 6/6、GUI `/warnaserror+` ＆ `--self-test` 全 PASS［100/125/150% DPI 0 クリップ］）、**WDK PREfast 12/12 TU 欠陥 0**（`nuddc_drv` 8/8 + `nuddc_ks` 4/4）、**MSVC `/analyze /analyze:external- /WX` 欠陥 0**、CTest Debug x64（6/6）・`/analyze` x64（6/6）・Release x86（6/6）・**x64 Release ソーク全 PASS**、独立レッドチーム再監査 **0 欠陥 / 0 リグレッション**。

</details>

---

## `v1.2.8`（2027-01-01 — 安定版 / Latest 推奨版）

常時 100% ビットパーフェクト再生と従来の設定互換を維持したまま、旧安定版 `v1.2.5` 以降の先行版（`v1.2.6`・`v1.2.7`）および Round-4 / Round-5 の最新改善をすべて統合した **新しい安定版（Stable / Latest 推奨版）** です（`v1.2.7` からの純増分を以下に記載、`v1.2.6` / `v1.2.7` の詳細は直下の各節を参照）。

### 音質・静粛性への寄与
- **再生ソフトの専用コア隔離汚染を防止（ASIO 64-bit / 32-bit 両対応）**：音楽再生ソフトを専用 CPU コアへ固定している環境（隔離コア＋`NO-MMCSS` や Process Lasso 等）でアプリ内から「ASIO コントロールパネル」を開いた際、親プロセスのコア固定設定がそのまま `.NET WPF` 製コントロールパネルへ引き継がれてオーディオ専用コアを汚染してしまう問題を解消しました（コア固定時は一時停止起動で全コア親和性へ復元してから再開、未固定の通常環境では追加負荷ゼロ）。あわせて `C:\` / `\\?\C:\` 直下配置時の作業フォルダ指定も修正しています。
- **再生停止フェード中のライブ URB 長変更による停止クリック／ポップを防止**：再生停止の 16 ms フェードアウト中（`STOPPING`）に外部から `--urb` 長を同時変更しても、停止開始時の URB 長をラッチ固定してフェード打ち切りやタイムアウト強制パージを起こさないよう保護しました（定常再生コード・構造体サイズともに増分 0 B）。

### バグ修正 ＆ 安定性・使いやすさの改善
- **スリープ復帰後のビットパーフェクト保護 ＆ 永久固着を防止**：UAC2 制御転送（EP0）の一時エラーへ 1 回自動リトライ（抜線時は即中断）を集約し、S3/S4 スリープ復帰（`D0Entry`）のポート安定待ちでも最大 2 回リトライ＆全滅時は安全な非同期デバイス再起動（`WdfDeviceFailedAttemptRestart`）を要求するよう強化しました。
- **クロックロック待機中の USB 抜線レスポンスを即時化（最大 200 ms → 0 ms）**：サンプルレート切替のクロックロック待機ループ中に抜線やスリープ移行が起きた際、待機を続けず即座に中断するよう改善しました。
- **ASIO 停止中の再生位置（`getSamplePosition()`）後退バグを修正**：`stop()` がワーカースレッド終了を待つわずかな間に `getSamplePosition()` が一瞬 `0` へ巻き戻る ASIO 2.2 仕様違反を修正し、停止完了まで単調増加（`ASE_SPNotAdvancing`）を維持するようにしました。
- **ASIO のレイテンシ報告精度を修正**：DAW・再生ソフトへ返す出力レイテンシ（`getLatencies()`）の 1 ブロック分過大報告と、`kAsioGetInternalBufferSamples` の報告値を実測リング挙動と厳密一致するよう修正しました。
- **フィードバック異常時の USB エラーコード記録を補完**：フィードバック受信エラー時に発生した `USBD_STATUS` エラーコードを `LastUsbdStatus` へ記録するよう修正しました（通常停止キャンセルや正常コードで直前エラーを上書きしない保護付き）。
- **CLI（`nuddc-ctl.exe`）の軽量化 ＆ 表示精度改善**：内部バッファの軽量 RAII 化とブール設定の表駆動化で実行コードサイズを **-832 B** 削減し、`ExtFlags` のステータス優先表示および 44.1 kHz WASAPI `PREROLL_MS` 上限超過の誤判定を修正しました。
- **コントロールパネル（`NuddcPanel.exe`）の使い勝手と応答性を改善**：
  - ライブ監視 ON 中に「統計」「機能一覧」「クリア」を表示していても 1 秒更新で上書きされないよう修正（「状態更新」時は最新診断へ復帰、`統計` 取得時の画面状態同期も追加）。
  - 二重起動時の既存ウィンドウ最前面化（`AllowSetForegroundWindow`＋UIPI 許可）を改善。
  - モード／プリセットカードのキーボード長押し連打防止・0 px フォーカス枠・重複 Tab 停止の解消、サブウィンドウ `Esc` 閉じ・メイン画面 `F5` 更新に対応。
  - 起動時・状態更新時の PnP／状態確認処理を完全にバックグラウンド化し、UI フリーズ防止と遅延停止時の自己キャンセル防止ガードを強化しました（常駐タイマー 0 厳守）。
- **公開ビルド／署名スクリプト（`build_public.ps1`）の安全化**：配布 ZIP・`SHA256SUMS.txt` の差し替えを一時ステージング＋バックアップ・失敗時ロールバック付き原子的置換へ強化し、末尾に明示的 `exit 0` を追加しました。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

個人用開発版コミット `8f80831`（Round-4）および `d6555b9`（Round-5）から公開汎用環境版（WDF/USBDI）へ安全に移植可能な項目のみを選別移植（Direct-xHCI / Track C 専用コード・`isTrackC`・`ExpectedTrackCClamp`・`VEN_1B21&DEV_2142`・`54dcfe3` は一切非混入、凍結 `driver/pacing_core.h` 差分 0 行）。

- **Round-5 移植（`d6555b9` 汎用部）**：
  - **`R5-K2`（`driver/driver.h`, `driver/stream_logic.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：`NUDDC_STREAM_ENGINE` バイト 423 の既存パディング `ReservedSessionPad` を `PostrollUrbMs` へ転用（構造体・Hot-6 とも **`+0 B`**）。`NuddcStreamStopBeginLocked` で `effUrbMs` をラッチし、`NuddcStepOutPostrollLockedCold` は `NuddcResolvePostrollUrbMs` を参照、全停止／異常クリア経路で `0U` 復帰（`R5K2PostrollUrbMsLatchAndConcurrentLiveTuningIsolation` PASS）。
  - **`R5-A1`（`asio/nuddc_asio.cpp`, `tests/test_asio_core.cpp`）**：`NuddcAsioDriver::stop()` の `m_running.store(false, release)` を `m_workerThread.Stop()` の直後（`m_stoppingWorker.store(false)`・`ResetPositionTracking()` の直前）へ移動（バイナリ **`+0 B`**、Page 0 完全無変化、`R5_A1_GetSamplePositionMonotonicDuringStopWorkerJoin` PASS）。
  - **`R5-K1`（`driver/stream_logic.h`, `driver/uac2_ctrl.{h,c}`, `driver/driver.c`, `tests/test_pacing.cpp`）**：`NuddcCtrlSendClassIf` へ一時非抜線 EP0 エラー 1 回リトライ（10 ms `NuddcWaitHwAbortableMs`）を集約、`NuddcEvtDeviceD0Entry` で S3/S4 復帰時最大 2 回リトライ（25 ms 割込可能待機）＋全滅かつ未抜線時は `ControlLock` 解放後に `WdfDeviceSetFailed(Device, WdfDeviceFailedAttemptRestart)` を呼び出しつつ **常に `STATUS_SUCCESS` 返却**（`R5K1TransientEp0RetryAndD0ResumeRestartPredicates` PASS）。
  - **`R5-K3`（`driver/stream_logic.h`, `driver/uac2_ctrl.c`, `tests/test_pacing.cpp`）**：`NuddcCtrlSetSampleRateAndSelectAlt` の 200 ms クロックロック待機ループへ `NuddcResolveClockLockPollAbortStatus`＋`NuddcWaitHwAbortableMs` を適用し、抜線／D0Exit を 0 ms 即時中断（`R5K3ClockLockPollFastDisconnectAbort` PASS）。
  - **`R5-S1/S2`（`build_public.ps1` 公開版適合）**：`release/` への配布 ZIP・`SHA256SUMS.txt` 配置をステージング生成＋バックアップ／失敗時ロールバック付き原子的置換へ改善し、末尾に明示的 `exit 0` を追加（公開版は毎回 10 年有効の使い捨て証明書を生成・即破棄するため恒久ストア期限判定は非該当）。
- **Round-4 移植（`8f80831` 汎用部）**：
  - **`A-R4-1`（音質直結 — `asio/nuddc_asio.{h,cpp}`, `tests/test_asio_core.cpp`）**：`controlPanel()` で `procMask != sysMask` 検知時のみ `CREATE_SUSPENDED` → `SetProcessAffinityMask(pi.hProcess, sysMask)` → `ResumeThread`（失敗時 `TerminateProcess`＋両ハンドル閉鎖）を実行し、`ExtractControlPanelWorkDir` で `C:\`・`\\?\C:\` 末尾 `\` を保持（`A_R4_1_ControlPanelWorkDirPreservesDriveRoot` PASS）。
  - **`A-R4-2`（`asio/nuddc_asio.{h,cpp}`, `tests/test_asio_core.cpp`）**：`ComputeAsioOutputLatencyInfo` / `QueryCurrentOutputLatencyInfo` で `getLatencies()` と `kAsioGetInternalBufferSamples` を統一（`A_R4_2_GetLatenciesAndInternalBufferSamplesAlignment` PASS）。
  - **`TA-F1a`（`driver/stream_logic.h`, `driver/stream_engine.c`, `tests/test_pacing.cpp`）**：コールド `NuddcHandleFbErrorLockedCold` の停止キャンセル早期リターン直後へ `eng->LastUsbdStatus` ラッチを追加（`TaF1aFbErrorUsbdStatusLatch` PASS）。
  - **`C-R4-3`＋汎用修正（`ctl/ctl_core.cpp`, `tests/test_ctl_core.cpp`）**：`HeapBuf<T>` RAII 化、`ParseTuneArgs` 6 トグル表駆動化、`FormatExtFlagsTo` `STAT` 優先順修正、44.1 kHz WASAPI `PREROLL_MS > 200 ms` 超過 `[WARN]` ガードを追加（`C_R4_3_ExtFlagsStatusPriorityAndBoolToggleTable` PASS）。
  - **`G-R4-1〜4`（`gui/NuddcPanel.cs`）**：`DiagReportKind`＋`CompleteDiagnosticReport`、`AllowSetForegroundWindow`＋UIPI、`SelectableCard` 長押しガード・0 px フォーカス枠・`_rowNoMmcss.Focusable=false`・`Esc`/`F5`、`StartRefreshStatus` 完全バックグラウンド化＋`_statusEpoch` 遅延停止安全ガードを実装（常駐タイマー 0、自己テスト全 PASS）。
- **実バイナリ `dumpbin` A/B 実測（`v1.2.7` 公開版 `/MT` 対比）**：
  - `nuddc_drv.sys`：`.text = 0x07340`（8 pg ≤ `0x8000`, 余白 `3,264 B`, 全域 **0 XMM/YMM/ZMM**・**0 CRT `memcpy`/`memset`**・**0 `FNODOBFM`** [`.sys`/`.pdb`]）、**`PAGE = 0x08DF0`（9 pg ≤ `0x9000`, 余白 `528 B`）**、**Hot-6 終端 `0x2C42`（`< 0x3000`, 2 pg, `+0 B` 完全不変, `NuddcOutUrbCompletion` スタック `0x160`）**。
  - `nuddc_ks.sys`：`.text = 0x007BE`（1 pg, `+0 B`, 0 XMM / 0 `memset`）、`.rdata = 0x00F34`（1 pg, `+0 B`）。
  - `nuddc_asio64.dll`（静的 CRT `/MT`）：`.text = 0x17C00`（24 pg, R4 比 **`+0 B`**, Locked PE `41 → 41 pg` [`+0 pg`]）、**Page 0（`0x1000..0x1FFF`）1,119 命令中 0 命令変化**、`lfence = 0`、`_Atomic_* = 0`、非 SSE2 ホット関数 0 XMM / 0 STLF。
  - `nuddc_asio32.dll`（静的 CRT `/MT`）：`.text = 0x16C0C`（23 pg, R4 比 **`+0 B`**, Locked PE `34 → 34 pg` [`+0 pg`]）。
  - `nuddc-ctl.exe`（静的 CRT `/MT`）：`.text = 0x20060`（33 pg, `v1.2.7` 比 **`-832 B`**, R4 比 `+0 B`）、`.rdata = 0x10308`（`-16 B`）。
- **QA ゲート**：Release/Debug x64・x86 全ターゲット 0E/0W、CTest x64/x86 Release & Debug 計 24 スイート 100% PASS（`test_pacing` 47/47・`test_asio_core` 49/49・`test_ctl_core` 18/18）、WDK PREfast 12/12 TU 欠陥 0、ユーザー空間 MSVC `/analyze` 欠陥 0、`InfVerif` 6/6 VALID、`ApiValidator` 2/2 Universal、`Inf2Cat` 3/3 VALID、`NuddcPanel.exe` `/warnaserror+` ＆ `--self-test` 全 PASS（100/125/150% DPI）。

</details>

---

## `v1.2.7`（2027-01-01 — 先行版 / Preview）

常時 100% ビットパーフェクト再生と従来の設定互換を維持したまま、**親・子ドライバの常駐コード完全 0-XMM 化と大幅軽量化、ASIO 再生コアのさらなる静音・軽量化** による音質面の改善と、**スリープ復帰・USB 異常停止・CLI 診断・コントロールパネルの不具合修正および操作性向上** を行った先行版アップデートです。

### 音質・静粛性への寄与
- **親ドライバ（`nuddc_drv.sys`）の常駐領域を完全 0-XMM 化 ＆ 再生中核を 2 ページ内へ再収容**：再生中に毎ミリ秒動く中核 6 関数をメモリ 2 ページ（8 KiB）以内へすっきり収め直して CPU の命令キャッシュ効率を改善し、常駐コード全域から余計な XMM（SIMD）命令・共通メモリ関数・不要文字列を完全追放しました。
- **ASIO 再生コアを真の 0-XMM 化 ＆ 毎ブロックの待ち時間を解消（64-bit / 32-bit 両対応）**：再生位置・時刻の受け渡し方法を見直し、厳格な `0-SIMD` / `0-SIMD-NT` モードで最後まで残っていた XMM 命令の起床と、全モード共通で毎ブロック起きていた微小な CPU 待ち（STLF）を解消。不要チェック整理とあわせてメモリ常駐ページを 64-bit / 32-bit とも **-1 ページ（-4 KiB）** 削減しました。
- **WASAPI 子ドライバ（`nuddc_ks.sys`）の常駐コードを約 40% 縮小 ＆ 完全 0-XMM 化**：初期化処理経由で常駐領域へ紛れ込んでいた不要な XMM 関数を一掃し、常駐コードサイズを **`3,302 B → 1,982 B`（-40.0%）** まで大幅にスリム化しました。

### バグ修正 ＆ 安定性・使いやすさの改善
- **スリープ復帰時に WASAPI 再生が固まる不具合を根絶**：スリープ復帰に失敗した際、親ドライバの通知と子ドライバの失敗記録の順番がすれ違って再生ソフトや Windows の音声機能が永久待機になる競合を修正しました。
- **USB エラー放置時の帯域固着・スリープ阻害・残存エラーを解消**：再生中に USB 異常で強制停止したあと音楽アプリが停止を呼ばず放置しても、裏で自動的に帯域・電源ロック（自動スリープ抑止）・占有状態を安全に解放し、次の停止・再開で残存エラーが残らないよう改善しました（WASAPI／ASIO 間の巻き添え干渉も防止）。
- **異常終了・スリープ停止時のクロック学習汚染を防止**：USB エラーやスリープ停止のタイミングで誤ったクロック値が学習キャッシュへ保存されないよう保護を追加しました。
- **ASIO の USB ポート差し替え・再接続後の復帰を改善**：ポート差し替え等でデバイス経路が変わった場合でも、リセット要求時に自動で新しい機器を見つけ直して安全に復帰できるよう改善しました（抜線時のハンドルリーク 0）。
- **CLI（`nuddc-ctl.exe`）を大幅軽量化 ＆ 352.8/384 kHz WASAPI の誤警告を解消**：出力処理を刷新してバイナリを **-5 ページ（約 25 KB）** 軽量化し、`--help` の末尾切れ修正に加え、`352.8 / 384 kHz` WASAPI 再生時に正常な自動制限が誤って警告（`[WARN]`）扱いになる不具合を直しました。
- **コントロールパネル（`NuddcPanel.exe`）のキーボード操作対応・要再起動案内・カスタム CPU 保持を強化**：全トグルを `Tab` / `Space` / `Enter` / 左右キー操作および長押し連打防止に対応させ、カスタム設定保存時に専用の `--asio-cpu` 指定も保持できるよう改善。あわせてドライバ切替後の要再起動案内と `NO-MMCSS` 実稼働表示を強化しました（新規タイマー・常駐監視は一切追加していません）。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

Track C `v0.7.1.0` の汎用安全項目（Item 4A / Item 7 / Item 8 / Item 6 検証 / §5 テスト）、Track A `v1.1.0.28` の汎用安全項目（ASIO A1–A3 / カーネル B1–B4 / CLI C1 / GUI C2 汎用部）、および Track A 深層改善（`04b845c` 汎用部：KA-1 / KA-2 / C1 / A3+A4 / G2+G3）のみを公開 WDF/USBDI 版へ移植しています（Direct-xHCI / Track C 専用コード・`UNSIGNED_STAGING.lock`・`v334-like`・個人機固定 CPU ポリシーは一切非混入、凍結 `driver/pacing_core.h` 差分 0 行）。

#### 1. ASIO DLL 移植（項目 A1〜A4 — `asio/*`, `tests/test_asio_core.cpp`）
- **A1（`ReadInterpolatedPositionInto` — 真の 0-XMM ＆ 0-STLF）**：`TimingSnapshot` を trivial POD 化し、出力参照渡し `ReadInterpolatedPositionInto(shmHeader, sampleRateHz, _Out_ TimingSnapshot& out)` を `.text$01hot` 本体へ昇格（既存の値返し `ReadInterpolatedPosition` は `/OPT:REF` で DLL から消去される互換ラッパとして維持）。`out.systemTimeNs` を単調 CAS **前**、`out.samplePosition` を CAS **後** に独立 8B GPR ストア×2 で書き込み、`legacyPresented`/`legacyDpcQpc` をコールド `seq1 == 0U` 分岐へスコープ限定、非 10 MHz 経路をコールド `/Os` `ReadNon10MHzTimingCold` へ外出し。
- **A2（`CommitBufferBlock` 無検査高速パス＋単一 `.text$02warm` ラップ＋フォールバック Q 同期）**：`MmcssAudioThread::Start()` で `ringCapacityFrames`（2 の冪）と `0 < asioBufferFrames <= ringCapacityFrames` を起動時 1 回検証し、`.text$01hot` `WriteInterleavedToRingUnchecked` から毎ブロック 6 個の事前検査を撤去。折り返し分割は Page 0 内 `.text$02warm` `WriteInterleavedToRingWrappedWarm`（`0x1C10`、`InterleavePcmS32NoSimdNtUnfenced` 直後）1 関数へ統合。`352.8/384 kHz` `>= 8 ms → Q3` クランプの全 4 呼出元整合を確認・単体テスト化。
- **A3（`/O1 /Ob2 /GL` + `/OPT:ICF=8` + 安全 POD ゼロ化・`__forceinline` + x64 不要スカラ分岐整理）**：
  - `asio/CMakeLists.txt` で `/Ob*` を除去した上でコールド TU に `/O1 /Ob2 /GL`（`/Ob1 + /GL` LTCG 罠を完全回避）、ホット TU に `/O2 /Ob2 /GL`、`interleave_avx2.cpp` に `/O2 /Ob2 /arch:AVX2`（`/GL` なし）、リンカに `/OPT:ICF=8`、DLL ターゲット限定で `NUDDC_ASIO_DLL_BUILD=1`（`StandaloneAsioMessage*` 除外）を設定。
  - `NUDDC_ASIO_DLL_BUILD && _M_X64` で到達不能な x64 DLL `InterleavePcmS32_Scalar` / `InterleaveNullSafe_Scalar` および `!hasSse2` 分岐を整理し、`InterleavePcmS32_Avx2` の null チャンネルフォールバックを `NuddcInterleavePcmS32NoSimd` へ統一（x86 DLL の `InterleavePcmS32_Scalar` と全単体テストは完全維持）。
  - `ReadCurrentThreadIdFast()` / `IsRunning()` / `IsOnWorkerThread()` / `OnHostOutputReady()` に `__forceinline` を付与し、`outputReady` の `gs:[48h]` / `fs:[24h]` インライン展開を保証。`NuddcAsioDriver`（`m_lc` / `m_shm`）等の純 POD 領域をネスト構造体へカプセル化し、コールド `/Os` `ZeroBytesNoSimd` による UB ゼロ初期化を実装。
- **A4（`ReleaseStreamAndReopenHandle` 再列挙フォールバック — `asio/nuddc_asio.{h,cpp}`）**：純コールドポリシーテンプレート `EnumerateOpenAndQueryCapsCore` / `ReopenOrFallbackReenumerate` と `ResetDeviceHandleExclusive` / `EnumerateOpenAndQueryCaps` を導入し、`init()` と共通化。`ReleaseStreamAndReopenHandle()` では既存の高速 `OpenDeviceHandle()` を最優先し、失敗時のみ `EnumerateDevicePath -> ResetDeviceHandleExclusive -> QueryCaps()` へフォールバック。`QueryCaps()` 等の全失敗経路で `ResetDeviceHandleExclusive(INVALID_HANDLE_VALUE, true)` を実行してハンドルリーク 0 を保証し、抜線時は即座に `m_initialized = false`＋`FreeDoubleBuffers(true)` を維持（`A4_ReopenOrFallbackReenumerateRecoveryAndZeroLeak` で 7 ケース単体検証）。
- **実バイナリ `dumpbin` 実測（`v1.2.6` 公開版 `/MT` 対比）**：
  - `nuddc_asio64.dll`（静的 CRT `/MT`）：`.text = 0x17B80`（`99,568 B → 97,152 B`, **`-2,416 B` / `-1 pg`**；自前 150 関数 PDATA 合計 = **`0x85FA` ≤ `0x9000` [9 pg]**）、`.rdata = 0xB832`（`-352 B`, 12 pg）、`.data = 0x1C08`（2 pg）、**Locked PE `39 pg → 38 pg`（`-1 pg`）**。Page 0（`0x1000..0x1FFF`）は **0 命令変化**（`RunLoop` = `250` 命令、`WriteInterleavedToRingWrappedWarm` = `0x1C10`）、非 SSE2 ホット関数 **0 XMM / 0 YMM / 0 `lfence`**、`ReadInterpolatedPositionInto` 8B GPR×2（0 STLF）、全 `.text` で **`0` `std::_Atomic_*`**・**`0` `Standalone*`**・**`0` dead x64 `Interleave*_Scalar`**・**`0` ICF ホット/ウォーム誤統合**、`outputReady` `gs:[48h]` インライン、`Volatile = 0`、`CET = 1`。
  - `nuddc_asio32.dll`（静的 CRT `/MT`）：`.text = 0x16AFC`（`94,556 B → 92,924 B`, **`-1,632 B` / `-1 pg`**；x86 `InterleavePcmS32_Scalar` 維持＋A4 再列挙込み）、`.rdata = 0x756A`（8 pg）、`.data = 0x1300`（2 pg）、**Locked PE `34 pg → 33 pg`（`-1 pg`）**。Page 0 で **0 hot `lfence` / 0 STLF**、全 `.text` で `0` `std::_Atomic_address_as`/`_Atomic_reinterpret_as`・`0` `Standalone*`、`outputReady` `fs:[24h]` インライン、`Volatile = 0`。

#### 2. Track A 親・子カーネル移植（項目 B1〜B4・Item 4A/7/8・KA-1/KA-2 — `include/`, `driver/*`, `driver_ks/*`, `tests/test_pacing.cpp`）
- **KA-1（`nuddc_drv.sys` `.text` 全域 100% 0-XMM 化・余白奪還・`FNODOBFM` 除去）**：非ページ `__declspec(noinline)` `NuddcZeroMemScalar` / `NuddcCopyMemScalar`（`volatile UCHAR*` 端数＋`volatile ULONG_PTR*` 8B ループ）を `driver/driver.c` へ実装し、`NuddcFillSilenceFrames`（DSD `volatile uint32_t*`）・`ZcStartFrames`（`volatile uint64_t*`）および全 CRT `memcpy`/`memset`・XMM インライン箇所を置換。`driver/ks_bus.c` の `WdfObjectReference`/`Dereference` は `.rdata` 1 バイト空文字列 `kNuddcKsEmptyRefFile` を渡す `WdfObjectReferenceActual`/`WdfObjectDereferenceActual` へ置換し、WDK PREfast `C6387` 回避と `FNODOBFM` 0 バイト（`.sys`/`.pdb` とも 0）を両立。
- **KA-2（非同期 DPC エラーのパッシブ完全クリーンアップ＋クロスオーナー隔離＋残存 `ERROR` 解除）**：
  - 非ページ `.text` の `NuddcEvtErrorCleanupWorkItem`（`ControlLock -> SpinLock`、0 `PersistLock`、`WdfWorkItemFlush` は `ControlLock` 外）を `NuddcShouldRunErrorCleanupTeardown` 冪等ガード付きで `NuddcStreamStopAndDrain(devCtx, canTalkToHw, TRUE, FALSE, FALSE)` へ拡張。
  - `NuddcStreamStopAndDrainInternal` Step 9 で `hwGone = (HardwarePresent == 0)` により `asioHdr->Consumer.StreamState`・`Shm.NotifyEvent`・`NuddcKsSignalAllNotifyEvents` を厳密クロスオーナー隔離。
  - 非ページ `.text` リーフ関数 `NuddcClearResidualErrorIfIdle(DevCtx, IncludeAsioShm)` を新設し、`NuddcKsCloseStreamLocked` / `NuddcKsStopWaveRtStream` は `IncludeAsioShm = FALSE`（`asioHdr` 非接触）、`NuddcHandleStop` は `IncludeAsioShm = TRUE`（片側クリア後の `asioHdr` 残存 `ERROR` も確実に同期解除）で呼び出し（`Ka2ErrorCleanupIdempotencyCrossOwnerIsolationAndResidualStopClear` で全真理値表を検証）。
- **B1（PPM キャッシュ異常終了／FB 劣化／スリープ停止汚染ガード — `driver/stream_logic.h`, `driver/stream_engine.c`）**：全 11 条件を検証する純 C `NuddcShouldFlushPpmCacheOnStop` と `NuddcOnValidFeedbackCommitted`（Sparse⇔Contiguous 復帰時の両モード劣化カウンタ同時クリア）を実装（Hot-6 増分 `0 B`）。
- **B2（Hot-6 2 ページ完全奪還 ＆ `OutUrbCompletion` スタック `0x160` — `driver/stream_engine.c`, `driver/stream_logic.h`）**：`NuddcPrepareOutSlotLocked` 等の引数圧縮・コールド外出しと `CompletedQpcTicks` 先行ロードにより Hot-6 を厳密 2 ページ内へ収容。
- **B3（S3 復帰 Path A/B・`nuddc_ks` 0-XMM — `include/nuddc_ks_bus.h`, `driver/*`, `driver_ks/*`）**：`NUDDC_KS_BUS_INTERFACE_VERSION` `1U → 2U`（`SignalNotifyEvents` 追加・Path A/B 順序保証）および `nuddc_ks.sys` `PAGE` 常駐 `NuddcKsZeroMemScalar`（23 箇所置換）を実装。
- **B4（WDK PREfast 12/12 TU 完全 0 欠陥化）**：全カーネル TU の SAL・境界ガード・`pacing_core.h` 周辺 `28170` 保護（`pacing_core.h` 変更 0 行）を完備。
- **実バイナリ `dumpbin` 実測（`v1.2.6` 対比）**：
  - `nuddc_drv.sys`：`.text = 0x7300`（`29,440 B`, **8 pg** ≤ `0x8000`, 余白 `3,328 B`, `c78a24c` 比 `-313 B`）、`.rdata = 0x1A50`（`-72 B`, 2 pg）、`.data = 0x388`（`-96 B`, 1 pg）、`PAGE = 0x8C70`（`35,952 B`, **9 pg** ≤ `0x9000`, 余白 `912 B`, `c78a24c` 比 `-272 B`, SpinLock/RaiseIrql **0**）。**`.text` 全域で 0 XMM / 0 YMM / 0 ZMM / 0 CRT `memcpy`・`memset`・`__cpu_features_init` / 0 `FNODOBFM`（`.sys`＆`.pdb`）/ 0 `DISPATCH_LEVEL → PAGE` 呼出**。**Hot-6 終端（`NuddcFbUrbCompletion`）= `0x2C42`（`< 0x3000`, `+0 B`・0 変化, 余白 `958 B`）**、`[0x1000..0x2C42]` 全域で **0 XMM / 0 `lfence` / 0 DIV / 0 `/GS` / 0 ObRef**、`NuddcOutUrbCompletion` スタック = **`0x160`**、`NuddcPrepareOutSlotLocked` = **`1,492 B`**。
  - `nuddc_ks.sys`：`.text = 0x7BE`（`3,302 B → 1,982 B`, **`-1,320 B` / `-40.0%`**, 1 pg）、`.rdata = 0xF34`（`-188 B`, 1 pg）、`.data = 0x370`（`-80 B`, 1 pg）、`PAGE = 0x30D2`（4 pg）。非ページ `.text` 全域で **0 XMM / 0 `memset` / 0 `__cpu_features_init`**、Hot-4＋`QueryBusPositionFast` = **`+0 B`**（`160/82/92/99/72 B`）。

#### 3. CLI / GUI 移植（項目 C1〜C2・G2〜G3 — `ctl/*`, `gui/NuddcPanel.cs`, `tests/test_ctl_core.cpp`）
- **C1（`ctl/` `StackBuf` 移行 ＆ `352.8/384 kHz` WASAPI 誤 `[WARN]` 修正）**：境界チェック・常時 NUL 終端・`INT64_MIN` 安全・ゼロ `vsnprintf` の `StrBuf` / `StackBuf<N>` へ移行し、`ctl/{ctl_core,main}.cpp` から `printf`/`snprintf`/`vsnprintf`/`ostringstream` を完全撤去。あわせて `ClassifyTuningClampsDiag` で `WAVERT_BUFFER` 要件を一切緩めずに（44.1 kHz 異常クランプ `[WARN]` を厳守）、`sampleRateHz >= 352800U` かつ `streamOwner == NUDDC_OWNER_WASAPI` かつ `RateChangePrerollMs <= 200 ms` 時のみ `NUDDC_CLAMP_PREROLL_MS` を許容して `ExpectedWaveRtClamp`（`[OK]`）を返すよう修正（`C1_HighRateWasapiPrerollClampNoFalseWarn` 単体検証済、`PrintDriverClampNote` `__declspec(noinline)` 化、Track C `C2` 除外）。公開版 `/MT` `nuddc-ctl.exe` は `.text = 0x203A0`（`151,408 B → 132,000 B`, **`-19,408 B` / `-4 pg`**, 33 pg）、`.rdata = 0x10318`（17 pg）、`.data = 0x1D38`（2 pg）、**Locked PE `57 pg → 52 pg`（`-5 pg`）**、`Volatile = 0`、`CET = 1`。
- **C2＋G2＋G3（`gui/NuddcPanel.cs` 汎用改善・キーボード操作・公開版 `--asio-cpu` 保持）**：
  - `DetectPnpBinding()` での `DN_NEED_RESTART` / `Code 14` 要再起動案内（`Code 52`/`Code 10` 実エラー非隠蔽）、停止時 `8 ms` プリセット検出、ゼロ正規表現 `TryExtractLiveAsioSchedulerFromLine` による `Sched=NO-MMCSS` 実稼働表示を実装。
  - **G2**：全 8 個の `SegmentedToggle` に `Focusable = true`・`FocusVisualStyle = null`・`BorderBrush` のみのフォーカス強調（`Thickness1` 維持で 100/125/150% DPI ズレ 0 px）・`HandleKeyAction(Key, bool isRepeat)`（`Space`/`Enter`/`Left`/`Right` ＆ `isRepeat=true` 連打抑止＋`ScrollViewer` スクロール抑止）を実装。
  - **G3（公開版汎用 CPU ポリシー適合）**：公開版の `BuildLivePresetRequest` が 4 種の標準プリセットすべてでユーザーの `--asio-cpu` を保持する仕様に合わせ、`DriverService.DetectMatchingPreset` は CPU 非依存を維持（固定 CPU #1/#2・`v334-like` 一切なし）。`CustomPresetData` / `CustomPresetStore` へ任意 HKCU 値 `TargetAsioCpu`（既定・旧版互換 `"keep"`、専用コア `"0".."63"` 保持、明示 `"auto"` 対応、`MatchesTuning` ＆ `ShouldAutoSaveBeforeBuiltInSwitch` 保護）を実装（新規タイマー 0・常駐監視 0・正規表現 0・Track C `G1` 非混入）。

#### 4. 全受け入れ検証ゲート通過実績
- **ビルド ＆ 静的解析**：Kernel x64 Release/Debug 0 エラー / 0 警告、**WDK PREfast 12/12 TU 0 欠陥**（`nuddc_drv` 8/8, `nuddc_ks` 4/4）；User-space x64/x86 Release/Debug 0 エラー / 0 警告、**ユーザー空間 `/analyze /analyze:external- /WX` 全 TU 0 欠陥**；WPF GUI `/warnaserror+` 0 警告・`--self-test`（100/125/150% DPI 0 クリップ・G2 キーボード／連打抑止・G3 公開版 CPU ポリシー・`NeedRestart`・`Sched=NO-MMCSS`・`Threads=10`）100% PASS。
- **CTest 4 構成全通過（6/6 スイート・121/121 テスト）**：x64 Release **10 周連続ソーク（60/60・フレーク 0）**、x64 Debug（6/6）、x64 Release-`/analyze`（6/6）、x86 Release（6/6）すべて PASS（`abi:5, pacing:43, uac2:4, spsc:6, asio:46, ctl:17`）。
- **INF / Universal / 公開衛生**：`InfVerif /v /w` ＆ `/v /u` **6/6 VALID**、`ApiValidator` **2/2 Universal**、`Inf2Cat` **3/3 PASS**、静的 CRT（3/3）、全 6 バイナリ `FileVersion=1.2.7.0`・パス漏洩 0、Pure 7-bit ASCII 100%（56/56）、`driver/pacing_core.h` 差分 0 行。

</details>

---

## `v1.2.6`（2026-12-31 — 先行版 / Preview）

v1.2.4とv1.2.5から止まっていた音質に関わる改善、v1.2.5のバグ修正を含む先行版アップデートです。常時 100% ビットパーフェクト再生と従来の設定互換を維持したまま、**ハイレゾ（352.8 / 384 kHz）再生の静粛化・再生中のムダな裏処理の削減** による音質面の改善と、**ASIO／WASAPI／コントロールパネルの不具合修正** を行っています。

### 音質・静粛性への寄与
- **352.8 / 384 kHz 再生をより静かに・音切れしにくく改善**：高レート再生時の USB 転送を `4 ms × 4 本` から `8 ms × 3 本` へ拡大しました。PC 側の割り込み回数を **半分（毎秒 250 回 → 125 回）** に減らしつつ、音切れに対する余裕も **1.5 倍（16 ms → 24 ms）** に広げています。
- **再生中のムダなメモリやり取りを削減**：ドライバ本体と ASIO 再生処理の間で再生位置や設定を共有する手順をひとまとめに整理し、毎回の USB 転送ごとに起きていた余計なメモリの読み込みや CPU コア間のやり取りを減らしました。
- **ASIO 再生の心臓部をさらに軽量化**：再生中に繰り返し動く中核部分から、普段使わない処理を外へ分離してさらに小型化しました（64-bit / 32-bit ともによりスリムに動作します）。

### バグ修正 ＆ 安定性・表示の改善
- **352.8 / 384 kHz の ASIO 再生で設定が強制上書きされていた不具合を修正**：ASIO 側が転送間隔を古い `4 ms` に固定してしまっていた問題を直し、新しい `8 ms × 3 本` 設定を正しく使って待機時間や遅延計算がズレないようにしました。
- **高レート WASAPI 停止後に設定変更すると制限が残る不具合を修正**：高レートで WASAPI 再生を止めた直後に待機状態で設定を変えた際、前の再生レートが残って設定が誤って制限される不具合を解消しました。
- **スリープ復帰トラブルや WASAPI 開始失敗時に固まる不具合を修正**：スリープ復帰時に機器を見失った場合や WASAPI の再生開始に失敗した場合でも、再生ソフトや Windows の音声機能が固まったり、前回の状態が残ったりしないよう安全化しました。
- **コントロールパネルと診断画面の誤表示・誤警告を修正**：`352.8 / 384 kHz` で「極限静音」を選んだときに誤って「カスタム」と表示される不具合や、正常な安全動作が診断画面で誤って警告扱いになる不具合を解消しました。あわせて上級者向け設定（`NO-MMCSS`）が実際に効いているかも確認しやすくしました。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

PCM 専用・常時 100% ビットパーフェクトおよび ABI 構造体互換（`NUDDC_ABI_VERSION = 0x00010000`）を完全維持したまま、`352.8 / 384 kHz` の `8 ms × Q3` 解禁・共有メモリ（SHM）の単一バースト集約・ASIO ホットコアの追加軽量化による音質・静粛性改善と、ASIO／カーネル／WaveRT／GUI／CLI の不具合修正を実施しています。

#### 音質・静粛性・同期精度への寄与（詳細）
- **`352.8 / 384 kHz` 再生時の USB 転送を `4 ms × Q4` → `8 ms × Q3` へ拡張（割り込み半減・余裕 1.5 倍）**：高レート PCM 再生時の USB 割り込み・DPC 頻度を **250 Hz → 125 Hz（-50%）** へ半減しつつ、インフライト余裕を `16 ms → 24 ms`（**+50%**）へ拡大。静的 DMA スラブも `24 / 28 KiB`（64 KiB 境界未満）に収めたまま、汎用 PC 環境での静粛性と音切れ耐性を同時に引き上げました（`<= 4 ms` 明示指定時は従来どおり `Q4` を維持、`352.8 kHz` の URB 同期時は手動 `ASIO Batch=2x`［`40 ms = 5×8 ms`］で完全整数同期に対応）。
- **カーネル共有メモリ（SHM）の更新を単一バーストへ集約し、コア間キャッシュ競合を削減**：毎 OUT URB で共有メモリ CL 2 へ 3 回行っていたメタデータ読取をホット領域内の **1 バイト判定（`ShmUrbMetaDirty`）** へ置換し、位置・時刻公開（4-store `TimingSeq`）も `KeMemoryBarrier()` 直前の **単一 CL 2 バースト** へ統合。xHCI DPC コアと ASIO ワーカースレッド間の無駄なキャッシュライン往復（MESI 競合）を削減しました。
- **ASIO 再生ホットコア（`.text$01hot`）をさらに小型・軽量化**：コールド経路の外出し・サイズ最適化とプリフィル重複排除により、x64 / x86 ともに ASIO 再生ループ中枢を **単一 1 ページ（4 KB）内へさらに圧縮**（`nuddc_asio64.dll` `.text$01hot -192 B`・`RunLoop -10 命令`・`ReadInterpolatedPosition -57 命令`、`nuddc_asio32.dll` `.text$01hot -304 B`・`ReadInterpolatedPosition -91 命令`、全 10 種 `0-SIMD*` カーネル XMM・`memcpy`・`memset` すべて **0** 維持）。

#### バグ修正 ＆ 安定性・診断の改善（詳細）
- **ASIO DLL が `352.8 / 384 kHz` の転送間隔を強制 `4 ms` へ上書きしていた不具合を修正**：全 7 箇所のキャッシュ・フォールバック処理がカーネル実効値（`8 ms × Q3` および旧 4 ms カーネル互換）をそのまま採用するよう修正し、プリロール・レイテンシ計算のズレを解消しました。
- **高レート WASAPI 停止後の待機中に設定変更すると旧レートで誤クランプされる不具合を修正**：WASAPI 停止後のアイドル時に `SET_TUNING_LIVE` を行うと停止済み WASAPI のサンプルレートが残って誤制限される問題を解消し、ASIO 未構成時は 44.1 kHz 基準・ASIO 構成済み時は SpinLock 同期済み ASIO レート基準で正しく評価するよう修正しました。
- **スリープ異常復帰・WASAPI 開始失敗時のハングおよび状態残留を修正**：
  - 親ドライバ（`nuddc_drv.sys`）で S3 異常復帰（機器消失／UAC2 再初期化失敗）および有効ハンドルでの `StartWaveRtStream` 失敗時に WaveRT 待機スレッドを即座に起床させ、アプリや `audiodg` のハングを防止。
  - 子ドライバ（`nuddc_ks.sys`）で失敗した `STOP→RUN` 後の `STOP` 遷移時に残存パケット状態・バッファを確実に清掃するよう修正（通常の冗長 `STOP→STOP` 時の事前書込音声保護は維持）。あわせて `m_ResumeFailed` の失敗再試行時保持と `wValidBitsPerSample == 0` の自動正規化を追加しました。
- **GUI・CLI のプリセット誤判定・診断誤警告・`NO-MMCSS` 実稼働表示を改善**：
  - GUI コントロールパネルで `352.8 / 384 kHz` の `極限静音`（`8 ms × Q3`・旧互換 `4 ms`）が「カスタム」へ誤転落しないよう修正し、設定ガイド文言を `8 ms × Q3` 仕様へ更新。
  - `nuddc-ctl diag` で高レート時の正常な安全クランプ（`8 ms Q4→3` 等）を `[INFO]`、`352.8 / 384 kHz` WASAPI の正常クランプを `[OK]` と判定するよう改善し、偽 `[WARN]` を解消（異常クランプや `<= 192 kHz` でのクランプは引き続き `[WARN]`）。
  - `nuddc-ctl stats` / `diag` に隔離コア限定 `NO-MMCSS` の実稼働状態（`NO-MMCSS` / `MMCSS`・ABI 互換維持）および `HKCU NoMmcssDedicatedCore`（ASIO／GUI と同一の厳密 `REG_DWORD == 1` 判定）の表示を追加しました。

#### 内部実装 ＆ 実測値（モジュール別）
- **親カーネルドライバ（`driver/` — `stream_logic.h` 新規追加）**：
  - `driver/pacing_core.h`：`NuddcTuningApplyClamp`（`352.8/384 kHz` `maxUrbMs=8`、`effUrb>=8` で `maxQueue=3`、`<=4` で `maxQueue=4`、`>=705.6 kHz` は `1 ms × Q4` 維持、小数ペーシング／IIR／Crystal Lock 演算は 0 行変更）・`NuddcCalcCompactAsioRingCap`（`>= 352800` `maxUrbMs=8`）を更新（公開版の要求値不変既定 `16 ms / Q3 / K=6` は維持）。
  - `driver/stream_logic.h` / `driver/stream_engine.c`：`NuddcCalcRatePoolLimits`（`352.8/384 kHz -> maxUrbMs=8, maxSlots=4, maxFbMs=16` でライブ `8ms×Q3 ⇔ 4ms×Q4` 切替保証）＆ `NuddcCalcOutPoolBytes`（`352.8k: 24 KiB`, `384k: 28 KiB <= 64 KiB`）、`NuddcPublishTimingSeq4Store` ＆ `NuddcSyncShmUrbMetaAndClearDirty`（`NUDDC_STREAM_ENGINE +0x15D` 1 B `ShmUrbMetaDirty`・全 7 遷移セット・`NuddcPrepareOutSlotLocked` `KeMemoryBarrier()` 直前収束＋retire/失敗/preroll コールド回収）、`NuddcShouldSignalWaveRtOnD0Resume`（`driver/driver.c`）、`NuddcShouldSignalWaveRtOnStartFail`（`driver/ks_bus.c`）、`NuddcResolveIdleTuningRateHz`（`driver/stream_engine.c`・`driver/shm_ring.c` SpinLock 同期 `FormatConfigured`/`ConfiguredRateHz`）、`NuddcComposeAsioInfoFlags`（IOCTL `0x808` bit 3 → bit 5 転送）を実装。
  - 実測（`v1.2.5` 対比）：Hot-6 = `6,684 B`（`< 8,192 B`・OUT ホット `5,760 B = 1.41 pg`・FB Hot-3 `+0 B`・`NuddcOutUrbCompletion -32 B / -2 ins`・0 XMM / 0 `lfence` / 0 DIV / 0 `/GS` / 0 ObRef）、`.text = 7 pg`、`PAGE = 9 pg`（SpinLock/RaiseIrql `0`）、`.data = 1,000 B (+0 B)`、PDB `_NUDDC_HOT_RUNTIME = 2,432 B (+0 B)`・`_NUDDC_OUT_URB_SLOT = 192 B (CL0 64 B)`。
- **WaveRT 子ドライバ（`driver_ks/`）**：
  - `driver_ks/minwavertstream.{h,cpp}`：`m_RunFailedSinceStop` 追加による失敗 `STOP→RUN` 後 `STOP` 清掃保護（通常 `STOP→STOP` 冪等性維持）および `m_ResumeFailed` 失敗再試行保持。`driver_ks/minwavert.cpp`：`wValidBitsPerSample == 0` 正規化＋`ValidBitsPerSample > 0` ガード。
  - 実測（`v1.2.5` 対比）：`.text = 3,302 B (+0 B・1 pg)`、Hot-5 全関数 `+0 命令`、`.data = 960 B (+0 B)`、`Volatile = 0`、ドライバ `.text` 0 XMM / 0 DIV / 0 `/GS` / 0 `memset`。
- **ユーザー空間（`include/`・`asio/`・`ctl/`・`gui/`・`tests/`）**：
  - `include/nuddc_abi.h`：`NUDDC_PROD_FLAG_NO_MMCSS_ACTIVE (1U << 3)` ＆ `NUDDC_ASIO_INFO_FLAG_NO_MMCSS_ACTIVE (1U << 5)` 追加（全構造体レイアウト完全不変）。
  - `asio/`：`ClampAsioUrbMsForRate` / `ClampAsioQueueCountForRate` / `ResolveAsioUrbAndQueueFromShm` / `ResolveAsioUrbAndQueueFromStats` 統一、コールド関数 `/Os` 化（全ホット関数・ステレオ変換カーネルは厳格 `/Ot`・0 行改変）、`ReadInterpolatedPosition` コールド 3 経路外出し、`start()` 非ラップ Buffer B プリフィル直接呼出、`RunLoop` `shm` ポインタ巻き上げ＋`st.baseProdFlags` 単一書込 Dekker 同期。実測：`nuddc_asio64.dll` `.text$01hot = 2,976 B (-192 B, <= 1 pg)`・`RunLoop 250 ins (-10 ins)`、`nuddc_asio32.dll` `.text$01hot = 3,552 B (-304 B, <= 1 pg)`・全 10 種 `0-SIMD*` 違反 0・`Volatile = 0`・x64 `CET = 1`。
  - `ctl/`：`ClassifyTuningClampsDiag`（`8 ms Q4→3` `[INFO]`・`4 ms Q4→3` `[WARN]`・`352.8/384 kHz` WASAPI `[OK]`）・`ReadHkcuDwordValue`（厳密 `REG_DWORD == 1` 判定・不正値 `[WARN]`）・`QueryRegBinaryU64Open`・`DiagEmitter`・`NO-MMCSS` ライブ可視化を追加。
  - `gui/NuddcPanel.cs`：`DetectMatchingPreset`・`GuideCatalog` 5 項目・`--self-test`・ドキュメントスクリーンショット（`v1.2.6.0`）を更新。
- **検証ゲート全通過**：Release（x64/x86/GUI）＆ Debug（x64）0 エラー / 0 警告、WDK PREfast `nuddc_drv` 8 TU・`nuddc_ks` 4 TU とも 0 欠陥、MSVC `/analyze /WX` 0 警告、CTest x64 Release 10 周連続全 PASS（フレーク 0）・x64 Debug 6/6・x86 `test_asio_core` 5/5（42/42）、GUI `--self-test` 全 PASS（100/125/150% DPI 切れ 0・`Threads=11`・`0 WM_SETTEXT`）、`InfVerif 6/6 VALID`・`Inf2Cat 3/3 PASS`・`ApiValidator 2/2 Universal`・静的 CRT 3/3・パス漏洩 0・Pure 7-bit ASCII 0 失敗。

</details>

---

## `v1.2.5`（2026-12-31 — 安定版 / Latest 推奨版・バグ修正）

カーネルドライバ（`.sys`）・ASIO DLL・CLI・GUI の動作ロジックおよび音質・静粛性プロファイルは `v1.2.4` と完全同一のまま、**導入・切替・アンインストール用スクリプト（`scripts\`）の不具合修正と安全性強化**のみを実施した安定版バグ修正アップデートです。

### バグ修正（導入・切替・アンインストール）
- **Hybrid ⇔ Direct 切替・アンインストール時にゾンビ再生デバイスが増殖する不具合を修正**：稼働中の WaveRT 子ドライバ（`nuddc_ks.inf`）に対する `/uninstall` 削除を完全廃止し、Hybrid 更新時はインプレース更新で Windows の既定再生デバイス GUID・音量設定を維持。Direct 切替およびアンインストール時は親ドライバ先行切替・子 PDO 消滅確認後に `/force` のみでパージする順序へ修正し、切替後の `SWD\MMDEVAPI` 状態検証（WMI ゼロ）を追加しました。
- **DriverStore のキャッシュにより旧 `.sys` が残留したまま更新完了扱いになる不具合を修正**：`pnputil /add-driver` の終了コード `259`（既存パッケージ再利用）時も含め、署名済み `.inf` / `.sys` の SHA-256（ロック中 `.sys` 対応・FIPS 準拠 `SHA256Cng`）を DriverStore 実体と厳密照合するよう修正。実機バインド後の SHA-256 検証および `SWD\MMDEVAPI` 検証の両方が通過した後にのみ旧パッケージをパージし、不一致や失敗時は旧パッケージを保持したまま自動ロールバックします。
- **既存ゾンビや無効化済み再生デバイスがある環境で切替が失敗する不具合を修正**：過去版でゾンビ再生デバイスが残っていた PC でも、新規増加がなければ `Hybrid ⇔ Direct` 切替を阻害せず警告付きで完了するよう改善。Windows のサウンド設定で NU-DDC を無効化（`DeviceState=0x10000001` / `2`）している環境でも Hybrid 更新が失敗しないよう修正しました。
- **アンインストール・エラー表示・特殊パス環境の細かな不具合を修正**：
  - 親ドライバの離脱が未完了（使用中など）のまま `nuddc_ks.inf`・削除スクリプト・公開テスト証明書を誤消去しない保護（`UNINSTALL INCOMPLETE (3010)` 明示）を追加。
  - コントロールパネル（`NuddcPanel.exe`）がログ内の文言で Code 52 やファイルロック等の実エラーを WASAPI 接続エラーへ誤分類しないよう出力表記を整理。
  - 出現が遅い USB ハブ環境での Hybrid 子 PDO 更新打ち切り修正、相対パス／`[ ]` を含むフォルダでの CWD ズレ修正、Step 11（ASIO 登録等）失敗時の不要なカーネルロールバック抑止、パージ失敗時の終了コード整合を修正しました。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

- **ゼロゾンビ KS 切替 ＆ WMI ゼロ `SWD\MMDEVAPI` 検証**（`scripts\_nuddc_public_common.ps1` / `scripts\install_or_switch.ps1` / `scripts\uninstall.ps1`）：
  - `Remove-NuddcPublicPublishedCustomInfsOrdered` を導入し、`nuddc_ks.inf` への `/uninstall` を完全禁止（`/delete-driver <oem> /force` のみ＋稼働中 `NUDDC_ENUM\VID_20B1&PID_3066&KS` バインド時の削除拒否ガード）。
  - `NuddcPublicInterop` へ `NeedRestart`（`DN_NEED_RESTART` / `CM_PROB_NEED_RESTART`）と `ReenumerateInstance()`（`CM_Reenumerate_DevNode`）を追加。
  - `Get-NuddcPublicKsMmdevapiEndpointReport` / `Wait-NuddcPublicKsMmdevapiReady` / `Test-NuddcPublicKsMmdevapiEndpoints` を追加（`HKLM\...\MMDevices\Audio\Render` 直接読取＋`cfgmgr32.dll` 突合、`NUDDC_ENUM\VID_20B1&PID_3066&KS` 厳格スコープ、`DisabledPresentCount` 追跡、切替前ベースライン＋`-PriorKsChildPresent` / `-PriorParentCount` による既存ゾンビ非増加判定）。
- **DriverStore SHA-256 整合保護 ＆ 安全ロールバック**：
  - `Resolve-NuddcPublicFullPath`（PS 5.1 基準・`[ ]` 含むフォルダ安全）＋`Get-NuddcPublicFileSha256`（`FileShare.ReadWrite | FileShare.Delete`＋FIPS 準拠 `SHA256Cng`）を導入。
  - `Get-NuddcPublicDriverStorePackageInfo` / `Get-NuddcPublicBoundCustomOemInfSet` / `Remove-NuddcPublicStaleUnboundPackages` / `Invoke-NuddcPublicStageDriverInf` / `Resolve-NuddcPublicStagedOemInf`（`0 / 259 / 3010`＋総当たり SHA-256 解決） / `Test-NuddcPublicKsChildMatchesStaged` / `Assert-NuddcPublicLiveDriverStorePackageMatches` / `Wait-NuddcPublicKsChildAbsent` / `Invoke-NuddcPublicSafeRollbackRestore` を実装。
  - 実行順序を `Assert-NuddcPublicLiveDriverStorePackageMatches` → `Test-NuddcPublicKsMmdevapiEndpoints` → 旧パッケージパージ（ライブバインド OEM＋`$staged*OemInf` 除外）へ厳格化し、Step 10 検証完了後に `$driverBindingMutated = $false` として Step 11 失敗時の不要ロールバックを防止。
  - Hybrid 子 PDO 待機ループの動的上限拡張（初回検出 `+12`・`ForceBind` 後 `+10`、上限 64）、`uninstall.ps1` の `-PreserveScripts:$driverRemovalIncomplete` ＆証明書保全、`NuddcPanel.cs` `FormatFriendlySwitchError` 非衝突表記統一、Direct/Hybrid パージ失敗時の `3010` 伝播を実施。
- **検証ゲート全通過**：PS 5.1 AST `0` エラー、Pure 7-bit ASCII・0 BOM・100% CRLF、WMI/CIM `0`、`nuddc_ks.inf` `/uninstall` `0`、クロスファイル呼び出し `70/70` 一致、PS 5.1 `StrictMode` 非破壊単体テスト `43/43 PASS`、CTest `6/6`・GUI `--self-test`・`InfVerif 6/6 VALID`・`ApiValidator 2/2 Universal`・`Inf2Cat 3/3 PASS`・静的 CRT `3/3`・パス漏洩 `0`。

</details>

---

## `v1.2.4`（2026-12-29 — 安定版 / Latest 推奨版）

`v1.2.1` 〜 `v1.2.3` の先行版で検証してきたすべての改善を統合したうえで、カーネル・ASIO・CLI・GUI・導入スクリプトの全層にわたる **命令キャッシュ（iTLB）極小化・再生中 EP0 制御通信の完全隔離・リアルタイムスレッドのページフォルト防止（RT6）・GUI 静音化（1 プロセス取得＆最小化自動停止）・スクリプト `cfgmgr32` 高速化** を仕上げた、**旧安定版 `v1.2.0` を置き換える新しい推奨版（Stable / Latest）** です。

### 音質・静粛性・リアルタイム性の改善
- **カーネルの再生ホットパスを 2 ページ以内へ完全圧縮（iTLB 圧縮）**：再生中に毎ミリ秒動く OUT / FB 送受信処理（Hot-6 関数・計 `6,620 B`）を `.text$01hot` へ 3 層再配置し、定常 OUT 経路を **1.39 ページ**（全体 2 ページ以内・XMM / 除算 / `lfence` / `/GS` すべて **0**）へ集約。Hybrid 子ドライバ（`nuddc_ks.sys`）も常駐 `.text`（`3,302 B`）と `.rdata`（`4,072 B`）をそれぞれ **1 ページ（4 KB）以内** へ極小化しました。
- **再生中の USB 制御通信（EP0）を完全隔離＆監視化**：EP0 制御系の関数をすべて非常駐 `PAGE` 領域へ退避し、再生中（`RUNNING`）に意図しない EP0 制御通信が走らないか監視するカウンタ（`StreamingEp0ControlCount`）を導入しました。
- **ASIO 再生コアを「単一 1 ページ（4 KB）」へ完結 ＆ ページフォルトを徹底防止（RT6）**：
  - x64 / x86 ともに ASIO 再生ループ中枢を `.text$01hot` 先頭 1 ページへ収容し、再生スレッドのスタック **32 KiB** 事前ロックおよび DLL の `.text` / `.rdata` / `.data` 3 セクション固定により再生中のページフォルトを防止。
  - `outputReady()` 内のスレッド ID 取得を Windows API 呼び出しから TEB 直接読み取りへ置換し、`0-SIMD` / `0-SIMD-NT` モードを純整数 4 倍ループ展開（XMM・`memcpy` ともに **0**）へ強化。
  - 32-bit（x86）版の位置補間から 64-bit 除算・乗算（`__aulldiv` / `__allmul`）と共有メモリロックを完全排除し、x64 版の CET（Control-flow Enforcement）有効化・不要 Volatile metadata ゼロ化も実施しました。
  - デバイス探索に軽量な `QueryDosDeviceW` 2 パス方式を優先採用し、初期化時の不要な DLL ロードを削減しました。

### コントロールパネル・CLI・スクリプトの静音化 ＆ 高速化
- **新コマンド `nuddc-ctl snapshot` で GUI の状態取得を「3 プロセス → 1 プロセス」へ統合**：従来 `caps`・`stats`・`diag` を 3 回起動（7 IOCTL）していた状態取得を 1 回の起動・1 ハンドル・4 IOCTL に集約し、GUI 更新時の CPU／プロセス生成負荷を大幅削減。ASIO バッファ変更も GUI から直接 HKCU へ書き込む方式へ軽量化しました。
- **GUI 最小化時のライブ監視自動停止を追加**：メイン画面または診断・ログ画面を最小化すると、1 Hz ライブ監視とカーネル側の `TelemetryLease` を自動で停止して完全静音へ復帰します（画面を戻しても勝手には再開しません）。
- **WPF 描画ノイズ・スレッド数の徹底抑制**：値が同じテキストや枠線の再代入を防ぐ WPF 差分ガード（定常監視時の不要な `WM_SETTEXT` **0 回**）、専用バックグラウンドスレッド化（`Threads=11` / `Handles=354` / `GDI=1` / `USER=8`）、設定適用後の手元データ即時反映を実装しました。
- **導入スクリプトから WMI / `Get-PnpDevice` を完全廃止（約 1,150 倍高速化）**：Windows 標準の `cfgmgr32.dll` 直接呼び出しへ置き換え、デバイス検索を約 3 秒 → 約 2.6 ms へ高速化。`CM_Get_Device_IDW` 正規化・`DN_STARTED` 判定整合・Hybrid 子デバイス検出時の空配列バグ修正・証明書照合の O(1) 化も実施しました。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

- **カーネル（`driver/`・`driver_ks/`）**：
  - KMDF 1.31（`K3b`・Win10 2004+）要件へ整合、`#pragma code_seg(".text$01hot" / ".text$02hot" / ".text$03hot")` の 3 層ホット配置により Hot-6 = `6,620 B`（定常 OUT `5,696 B` = 1.39 pg ≤ 2 pg、0 XMM / 0 DIV / 0 LFENCE / 0 /GS）、`PAGE` = `35,726 B`（8.72 pg ≤ 9 pg）。
  - `NUDDC_OUT_SUBMIT_PLAN`（64 B = 1 CL）、`DmaBufPages`、`NUDDC_STATS_RAW_SNAP`（264 B）、`StreamingEp0ControlCount`（`PAGE` 関数からのみインクリメント）を実装。
  - `nuddc_ks.sys`：`.text = 3,302 B`（0.81 pg ≤ 1 pg）・`.rdata = 4,072 B`（0.99 pg ≤ 1 pg）・`PAGE = 12,258 B`（2.99 pg ≤ 3 pg）、`ProcessLocalNotifyEvents` 統合、WDK PREfast（Debug x64）**0 警告**・ApiValidator Universal **2/2 PASS**。
- **ASIO / CLI（`asio/`・`ctl/`）**：
  - `.text$01hot` 単一ページ完結（x64・x86 とも `p0` 1 ページ完結）、`TryExtrapolateFrames10MHzU32`（x86 `__aulldiv` / `__allmul` = 0）、`MmcssThreadConfig` CL0 最適化、`0-SIMD` / `0-SIMD-NT` 4x `no_vector` 展開（0 XMM / 0 `memcpy`）。
  - RT6：TEB 直接 TID 読み取り、`ScopedRtStackLock`（32 KiB 2 段階 `VirtualQuery` 検証付）、`FindPeHotSectionsFromImage`（`.text`/`.rdata`/`.data` 3 セクション固定）、`QueryDosDeviceW` 2 パス探索優先、`/DELAYLOAD`（`CFGMGR32.dll` / `ADVAPI32.dll`）、`Volatile metadata = 0`、x64 CET `00000001`。
  - `nuddc-ctl snapshot`（4 マーカー・1 ハンドル・4 IOCTL・旧バイナリ向け 3 プロセス自動フォールバック付）。
- **GUI / スクリプト / ビルド（`gui/`・`scripts/`・`build_public.ps1`・`5_状態確認と診断.cmd`）**：
  - `gui/NuddcPanel.cs`：`snapshot` パーサ、`WritePreferredBufferToRegistry`、`StreamReaderBox`＋専用 `Thread` 実行、`UiTheme.Thickness{0,1,2}` 共有・WPF 差分ガード、`RefreshTuningVisualsFromLastStatus`、最小化自動停止（`_liveMonitorAutoStoppedByMinimize`＋自己テスト追加）。
  - `scripts/_nuddc_public_common.ps1` / `scripts/install_or_switch.ps1`：`NuddcPublicInterop`（`cfgmgr32.dll`＋`HKLM\Enum` 直参照、`CM_Get_Device_IDW` 正規化、`DN_STARTED` 整合、1024 B バッファ再利用、パイプライン非ラップ配列修正、O(1) 証明書照合）。
  - `build_public.ps1`：`dumpbin` 数値バージョン探索、`signtool` 一括署名、7-bit ASCII 検証対象拡大（`scripts\*.ps1`・`inf\*.inf`・`gui\build_gui.ps1`）。

</details>

---

## `v1.2.3`（2026-12-29 — 先行版 / Preview）

ABI・GUI レイアウト互換を 100% 維持したまま、ASIO 起動時の不要 DLL 排除・再生中キャッシュラインの追加圧縮・起動時スパイク耐性強化・WASAPI バッファ制御の静粛化・リング折返し最適化をまとめて実施し、コントロールパネルと README の解説も平易な日本語へ刷新した先行版アップデートです。

### 音質・静粛性・同期精度の改善
- **ASIO / CLI から不要な Windows システム DLL 13 本を完全排除**：デバイス探索を `SETUPAPI.dll` から軽量な `cfgmgr32.dll` へ完全移行し、ASIO ホスト起動時に巻き込まれていた不要 DLL 13 本（約 1.6 MB のメモリ・不要待機スレッド 2 本）を撤去。デバイス列挙も約 7 倍高速化しました。
- **全バイナリを大幅軽量化 ＆ ASIO 常駐コードページをさらに削減**：ASIO DLL から MSVC 遅延初期化ロック（`_Init_thread_*`）と `SleepConditionVariableSRW`／`WakeAllConditionVariable` 依存を完全撤去し、非再生系コードの小型化＋ホットパス最高速維持により、ロックされる ASIO 実行コードおよび Hybrid 子ドライバ（`nuddc_ks.sys`）のページ数をさらに削減しました。
- **再生中に書き換わるキャッシュライン数をさらに削減**：カーネルのペーシング状態・OUT スロット・疎フィードバック（Sparse 1-pkt FB）スロットの配置を再設計し、不要な書込み専用フィールドを撤去。定常 Sparse 1-pkt FB 処理を 1 キャッシュライン（64 B）内で完結させ、Hot-6 完了処理もさらに小型化しました。
- **再生開始直後のクロック異常値（スパイク）耐性を大幅強化**：起動捕捉（Capture）を 0-DIV 3 点 Med3-Hampel 方式へ刷新し、1〜4 発目のどこに `±300 ppm` 級のスパイクが混入しても同期ズレ残留 **0.0000 ppm**・履歴窓への汚染 0 を達成しつつ、通常起動時の精度劣化も **0.000%** に抑えました。
- **WASAPI 再生の静粛性と安全制御を大幅改善**：厳密なフレーム数ベースの安全クランプへ統一し、音切れ防止の余裕を守りつつ WASAPI 排他（例：`foobar2000 Event 100 ms` 等）での転送間隔を `8ms×Q3 → 16ms×Q2` へ静粛化。周波数切替時の無音プリロール上限も滑らかに連続化し、ライブ設定変更の自由度を高めました。
- **ASIO メモリ直書転送のリング折返しを最適化 ＆ 停止／列挙の安全性を強化**：`SSE2-NT` / `0-SIMD-NT` モードでバッファ末尾から先頭へ折り返す際の書き込み完了同期（`_mm_sfence()`）を 1 回へ統合し、ライブ URB 縮小直後の停止フェード早期打切り防止・ppm キャッシュ初期化境界保護・GUI/CLI デバイス列挙の安全化も実施しました。
- **ASIO 単一コア自動追従 ＆ 上級者向け「隔離コア限定 NO-MMCSS（オプトイン）」を追加（既定 OFF）**：音楽プレーヤーを任意の単一隔離コアへ固定している環境では `--asio-cpu` を手動設定せずともそのコアへ自動追従し、5 重安全ガード（オプトイン・CPU #2 以上ハード固定検証・4 論理 CPU 以上・プロセス優先度 HIGH/REALTIME・メモリピン留め＋`HARDWS_MIN`）をすべて満たす上級環境に限り、Windows（MMCSS）の毎秒約 196 回の優先度切替を止めて一定の最上位優先度で動作できます（通常環境は既定 OFF・条件未達や再生中のコア解除時は自動で標準 MMCSS へ安全復帰）。

### コントロールパネル ＆ ドキュメントの改善
- **GUI に上級設定欄 `[上級者向] 隔離コア限定 NO-MMCSS（オプトイン）` を追加**：右側カード（`Crystal Lock` の直上）および説明一覧ウィンドウへ追加し、UAC 不要の HKCU 保存・警告確認ダイアログ（既定「いいえ」）・ライブ監視競合保護を実装しました。
- **WASAPI 自動調整時の GUI 表示を正確化**：`URB Queue（同時転送本数）` 行にも実効値タグ（`→Q2` 等）を表示できるよう対応し、転送間隔のみ／同時本数のみ／両方調整時のステータス表記を「`WASAPI再生中は...`」へ統一（未取得時の誤表示フォールバック保護も追加）。
- **設定ガイドを「結論先出し・専門語ゼロ・1 行箇条書き」へ刷新**：`ASIO Batch`・`URB同期バッファ`・`Pacing`・`ASIO SIMD` の解説文を GUI（右下ライブガイド＋詳細説明一覧）と `README.md` で完全統一し、`176.4 kHz` の URB 同期（通常・長め共通、7056 fr）で完全同期させる手動 `2x` 案内や「迷ったときの選び方・聴き比べのコツ」を追加しました。
- **ガイド表示の保護 ＆ スクリーンショット刷新**：右下ライブガイドへ縮小・高 DPI 時の自動スクロール保護（通常画面ではスクロールバー非表示）を追加し、`--self-test` へ禁則語ガードおよび `cfgmgr32` Multi-SZ 検証を追加。`README.md` の GUI スクリーンショットも `v1.2.3.0` / `SSE2-NT` 基準へ更新しました。

<details>
<summary>技術的な変更詳細を見る（開発者・詳しい方向け）</summary>

- **`[S-1]` `SETUPAPI.dll` → `cfgmgr32.dll` 完全置換 ＆ 不要 DLL 13 本撤去**（`asio/nuddc_asio.{h,cpp}` / `asio/CMakeLists.txt` / `ctl/ctl_core.{h,cpp}` / `ctl/main.cpp` / `ctl/CMakeLists.txt`）：
  - `asio` から `#include <setupapi.h>`・`setupapi` リンクを完全削除し、`LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)` による動的解決（全終了経路で `FreeLibrary`・`CR_BUFFER_SMALL` 最大 4 回リトライ・`stackBuf[1024]`＋上限 `1048576` 文字 [2 MiB]＋NUL 終端保証）へ移行。
  - `ctl` も `cfgmgr32` / `advapi32` のみリンクし、`CM_Get_Device_Interface_List*`・`CM_Get_Device_ID_List*`・`CM_Locate_DevNodeW`・`CM_Get_DevNode_Registry_PropertyW` へ置換（`nuddc_asio64/32.dll`・`nuddc-ctl.exe` すべてで `SETUPAPI` / `WINTRUST` / `CRYPT32` / `bcrypt` 依存 0）。
- **バイナリ最適化 ＆ 無駄コード削減 ＆ 汎用監査バグ修正**（`driver/` / `driver_ks/` / `asio/` / `ctl/` / `gui/`）：
  - **`driver_ks`**：`nuddc_ks.vcxproj` Release を `/O1 /Os` 化し、非ページ Hot-4 WaveRT 関数（`GetPosition` / `SetWritePacket` / `GetOutputStreamPresentationPosition` / `GetPacketCount`）のみ `#pragma optimize("t", on)` で最高速維持。未使用 `POOL_TYPE` `operator new/delete` および書込専用 3 メンバ（`m_ContainerBitsPerSample` / `m_ActualBytes` / `m_NotificationCount`）を削除。
  - **`asio`**：`mmcss_thread.cpp` / `interleave_simd.cpp` の関数内 `static` を単一 `ResolveKernel32Proc`＋名前空間 `std::atomic` キャッシュへ置換し、MSVC マジック静的ガード（`_Init_thread_* = 0`）と `SleepConditionVariableSRW`／`WakeAllConditionVariable` インポートを完全削除。コールド COM 3 TU（`dllmain.cpp` / `class_factory.cpp` / `nuddc_asio.cpp`）のみ `/O1` 化（D9025 警告 0・ホット 3 TU は厳格 `/O2`・`outputReady()` は `/Ot` 維持、`DeviceIoControlRetryBusy` `noinline` 化）、stats→tuning キャッシュ同期を `ApplyStatsTuningToCache` / `SyncCachedTuningFromStats` へ統合、未使用 `ShmInterlockedOr32()` および起動前重複ピン留め（`m_prePinnedOnStart`）を削除、`InterleavePcmS32_Scalar` を厳格 `0 XMM` 化。
  - **`driver`**：`NuddcInvalidatePpmCacheLocked` の `RtlZeroMemory` 範囲を `[CachedRate16_48 .. CachedFamilyValid]` へ明示限定（連続性 `C_ASSERT` 追加）、`NuddcStreamStopBeginLocked` のドレイン待機計算へ実インフライト `OutSlots[s].UrbMsInFlight` 合計を採用（ライブ URB 縮小直後の停止フェード早期打切り防止）、`ioctl.c` / `ks_bus.c` の重複 `NuddcKernelSampleRateToBit` 呼び出しを `rateBit` へキャッシュ、到達不能・恒真判定（`ioctl.c` / `stream_engine.c` / `pacing_core.h`）を整理。
  - **`ctl` ＆ `gui`**：`ctl/main.cpp` から未使用 `<cmath>` を削除し `RegQueryValueExW` / `CM_DRP_DRIVER` の NUL 終端を明示保護。CLI / GUI に残っていた旧プリセット名 `v334-like` を `compat` へ完全統一。`gui/NuddcPanel.cs` の `FindFirstNuddcDeviceInterfacePath()` へ `CR_BUFFER_SMALL` 最大 4 回リトライ・`1048576` 文字上限・`VID_20B1&PID_3066` 優先 Multi-SZ 走査を追加。
- **`[A-2]` 厳密フレーム領域 WaveRT クランプ統一 ＆ プリロール連続化 ＆ GUI 表記改善**（`driver/pacing_core.h` / `driver/stream_engine.c` / `gui/NuddcPanel.cs`）：
  - `PAGE` ヘルパ `NuddcIsWasapiUrbQueueSafe` / `NuddcCalcWasapiSafeUrbQueue` へ統合（`Hot-6 +0 B`、Event `+100 ppm` / Push `+500 ppm`＋Shared/`<= 12 ms` 余裕ガード）。`NuddcCalcPoolGeometry` を `(maxUrbMs, Q2)` / `(1 ms, maxSlots)` の 2 重クエリ化し、`RateChangePrerollMs` 上限を `periodMsRound` 基準の `min(200, periodMsRound * 2)` へ連続化。
  - `gui/NuddcPanel.cs` で `_rowQueue`（`URB Queue` 行）を紐づけて `urbClamped` / `queueClamped` を厳密分離（`HasValues == false` や `Eff == 0` 時は `"0ms"` / `"→Q0"` を描画せず `"安全制限を自動適用中"`＋空タグへフォールバック）し、WASAPI 調整ピル文言を統一。
- **`[B-2]` `interleave_simd.cpp` リング折返し単一 `_mm_sfence()` 統合**（`asio/interleave_simd.cpp`）：
  - `SSE2-NT` / `0-SIMD-NT` の非インライン・非フェンス内部コアを分離し、`WriteInterleavedToRing` / `WriteSilenceToRingForMode` の 2 セグメント折返し外側で `_mm_sfence()` を 1 回だけ実行（公開単体カーネルの `_mm_sfence()`・`0-SIMD-NT` の `0 XMM`・`RunLoop +0 B` を維持）。
- **`[K2-P1]` ダーティ CL 追加圧縮 ＆ デッドフィールド撤去 ＆ 1-CL 疎 FB 完結化**（`driver/pacing_core.h` / `driver/driver.h` / `driver/stream_engine.c`）：
  - `NUDDC_PACING_STATE`（`224 B` 不変・暗黙パディング 0）を RO/起動専用（`0..103 B`）・FB 専用 RW（`104..167 B`）・Q16.48 コア＋`Rate32_32 (@208)`/`PhaseAcc32_32 (@216)`（`168..223 B`）へ分離し、末尾 CL `0x7C0` を `Engine.SubmittedFrameIndex` と共有。
  - `NUDDC_OUT_URB_SLOT`（`192 B` 不変）から書込み専用デッドフィールド `ZeroCopyStartFrame`（11 書込 / 0 読出）を完全撤去し、`SubmitSp` を `+0` へ配置（CL1/CL2 100% RO）。
  - `NUDDC_FB_URB_SLOT`（`128 B` 不変）の `FbMsInFlight`/`SubmittedPackets` を `uint8_t` へ狭幅化し、Sparse 1-pkt FB の全ホット RW/RO フィールドを CL0（`0..63 B`）へ完結収容（CL1 アクセス 0）。
- **`[B3-Med3Hampel]` 0-DIV 3 点 Med3-Hampel 起動捕捉**（`driver/pacing_core.h`）：
  - 64-bit 逆数テーブル＋`((cnt - 1U) & 15U)` マスクの `NuddcDivSmallToQ32`（`0 div/idiv`・`0 lfence`・`0 XMM`・`0 /GS`・`|dSum| < 429M` で 0 ULP）を導入。
  - `NuddcPacingSnapAndRecapture`（`resetHist != 0 || CaptureRemaining > 0` 履歴初期化）と `NuddcPacingCaptureStep`（Sample `#0/#1/#2/#3+` Med3-Hampel インライア平均＋スパイク棄却時の `FbHist16_16[0..2]` 必須サニタイズ、`+0 B` 構造体増分）を実装。
- **`[B-1]` ASIO 単一コア自動追従 ＆ 隔離コア限定 `NO-MMCSS` オプトイン（5 重安全ガード付・既定 OFF）**（`asio/mmcss_thread.{h,cpp}` / `asio/nuddc_asio.{h,cpp}` / `gui/NuddcPanel.cs`）：
  - `ResolveAutoFollowTargetCpu` / `ResolveEffectiveAsioTargetCpu` を `Start()`・`ThreadEntryProc()`・`ApplyRequestedAffinity()` の 3 箇所へ統一適用（単一ビット `ProcessAffinityMask` 環境は任意の論理コアへ自動追従、複数コア環境は公開版既定 `auto` を 100% 維持・`RunLoop()` 本体 0 変更）。
  - `HKCU\Software\NuddcUnofficial\NoMmcssDedicatedCore`（`REG_DWORD == 1` 厳格一致・x64/x86 WoW64 共有・UAC 不要）による既定 OFF オプトインと `ShouldUseDedicatedCoreNoMmcss` 5 重ガード（`HIGH/REALTIME` 厳密等値比較・`VerifyCurrentThreadHardPinnedToCpu`・4 CPU 以上・`m_doubleBuf.IsLocked() && IsShmActiveRangeFullyLocked()`＋オプトイン時限定 `HARDWS_MIN` 有効化で既定 OFF の M4 クォータ挙動を維持）を実装。再生中に `SyncLiveTuningCold()` で `CPU < 2` 変更・ピン失敗・外部アフィニティ解除を検知したら `FallbackEnrollMmcssCold()` で即座に標準 MMCSS へ安全復帰（`m_hAvrt` / `m_usingNoMmcss` は `m_asioTime` 後方配置で `CacheLineOffsets` 64 B 配置不変）。
  - GUI 右側カード（`_rowCrystalLock` 直上）および `HelpReferenceWindow`（琥珀カード「上級」バッジを `CrystalLockAuto` 直上）へ `_rowNoMmcss` を追加し、警告確認ダイアログ（既定 `No`）・`CarryForwardLiveTickContext` 引き継ぎ・厳格 `RegistryValueKind.DWord` 型検証・`_switchConfirmOpen` / `++_statusEpoch` 競合遮断を完備。
- **GUI 解説刷新 ＆ テスト拡充**：`gui/NuddcPanel.cs`（`GuideCatalog` 4 項目平易化・`NoMmcssAdvanced` 追加・`BuildGuidePanelCard` `ScrollViewer` 保護・`--self-test` 禁則語 0 件＆通常画面スクロールバー非表示検査＆`[A-2]` クランプ／`_rowQueue`／`_rowNoMmcss` DPI 検査＆`cfgmgr32` Multi-SZ 検査・144 DPI プレビュー出力）、`README.md` 同期、`docs/images/` スクショ再生成、`tests/test_pacing.cpp` / `tests/test_abi_layout.cpp` / `tests/test_asio_core.cpp` / `tests/test_ctl_core.cpp` 追加。

</details>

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
