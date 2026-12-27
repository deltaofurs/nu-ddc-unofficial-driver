# ソースコードからのビルド手順（`BUILDING.md`）

本ドキュメントは、GNU GPL v3.0 ソースアーカイブから **NU-DDC Unofficial Minimal Driver (`v1.2.2`)** をご自身の環境でクリーンビルド＆テスト署名する手順を説明します。

---

## 1. 必要な開発環境（Windows 10/11 x64）

1. **Visual Studio 2022**（または Build Tools for Visual Studio 2022）
   - C++ デスクトップ開発ワークロード（MSVC x64/x86、Spectre 緩和ライブラリ含む）
   - CMake / CTest（VS 付属または単独インストール）
2. **Windows 10/11 SDK + Windows Driver Kit (WDK) 10**
   - KMDF 1.31 ヘッダ・ライブラリ、`Inf2Cat.exe`、`InfVerif.exe`、`SignTool.exe`、`ApiValidator.exe`
3. **.NET Framework 4.8**（Windows 10/11 標準搭載の `csc.exe` で WPF GUI をビルド）
4. **Steinberg ASIO SDK（GPLv3 選択）**
   - Steinberg の配布ガイドラインを尊重するため、ソースアーカイブには ASIO SDK 本体を同梱していません。
   - [Steinberg 公式ページ](https://www.steinberg.net/asiosdk) から最新の ASIO SDK をダウンロードし、展開したフォルダ内の `common/asio.h`、`common/asiosys.h`、`common/iasiodrv.h` が参照できるように配置してください：
     - 既定パス：`asio/third_party/asiosdk/`（その下に `common/iasiodrv.h` がある状態）
     - またはビルド時に `-AsioSdkDir <展開先パス>` を指定

---

## 2. 一括ビルド ＆ 単体テスト ＆ 検証

PowerShell（Windows PowerShell 5.1 / 64-bit）でリポジトリ直下に移動して実行します。

```powershell
# ビルド + CTest単体テスト + InfVerif(/u,/w) + ApiValidator + 静的CRT・パス漏洩検査 + GUIセルフテスト
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build_public.ps1 -Clean -AsioSdkDir "C:\path\to\asiosdk"
```

### ご自身のテスト証明書で署名したパッケージを作る場合
```powershell
# 使い捨てのテスト証明書を一時生成して署名し、秘密鍵は署名直後に自動破棄（システム証明書ストア非汚染）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build_public.ps1 -Clean -AsioSdkDir "C:\path\to\asiosdk" -CreateDisposableSignedRelease
```

> [!NOTE]
> 生成されたドライバを実際にインストールする際は、ソースツリー直下の `.cmd` をそのまま実行するのではなく、出力された **`release\NU-DDC_Unofficial_Driver_v1.2.2_win64.zip` を任意のフォルダへ展開** してから、展開先フォルダ内の `0_コントロールパネルを開く.cmd` または `1_インストール_Hybrid版（おすすめ）.cmd` を実行してください（ソースツリー直下には `drivers\hybrid` / `drivers\direct` が配置されないため）。

---

## 3. 主なビルド出力物

- `build/driver/x64/Release/nuddc_drv.sys`（親 KMDF 1.31 ドライバ）
- `build/driver_ks/x64/Release/nuddc_ks.sys`（子 PortCls WaveRT ドライバ）
- `build/vs2022-x64/bin/Release/nuddc_asio64.dll`（64-bit ASIO DLL・静的 CRT `/MT`）
- `build/vs2022-x86/bin/Release/nuddc_asio32.dll`（32-bit ASIO DLL・静的 CRT `/MT`）
- `build/vs2022-x64/bin/Release/nuddc-ctl.exe`（CLI 診断・チューニングツール・静的 CRT `/MT`）
- `gui/NuddcPanel.exe`（.NET 4.8 WPF コントロールパネル）

---

## 4. 検証ゲート

`build_public.ps1` は以下を自動検証します：
- **CTest 全 6 スイート**（ABI レイアウト、ペーシング、UAC2 パーサ、SPSC リング、ASIO SIMD/MMCSS コア、CLI コア）
- **`InfVerif /v /w` ＆ `/v /u`**（3 本の INF すべてが Universal / DCH 準拠 VALID）
- **`ApiValidator`**（`nuddc_drv.sys` / `nuddc_ks.sys` ともに Universal DDI 合格）
- **静的 CRT 検査**（`nuddc_asio64.dll` / `nuddc_asio32.dll` / `nuddc-ctl.exe` に `VCRUNTIME140` / `MSVCP140` 依存 0）
- **プライバシー・パス漏洩 ＆ バージョン整合検査**（全バイナリ内に `C:\Users\` 等のローカルパス混入 0、バイナリ `VersionInfo` / INF `DriverVer` / スクリプト版の完全一致、`scripts\*.ps1` の厳格 7-bit ASCII 検証）
- **GUI `--self-test`** 全項目合格

---

- License: GNU GPL v3.0 (`LICENSE`)
- `ASIO is a registered trademark of Steinberg Media Technologies GmbH.`
