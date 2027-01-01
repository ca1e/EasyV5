# 默认项目目录说明

本仓库整理了 STM32F411 / V5 固件提取、刷写工具与 SN→KEY 计算器，并按 **GitHub Pages 静态站点** 的方式组织：可直接发布的网页全部放在 `docs/` 下，固件与脚本源码保留在仓库其他目录。

```
默认项目/
├─ README.md                       本说明
├─ .gitignore
├─ .github/workflows/pages.yml     GitHub Actions：自动把 docs/ 发布到 GitHub Pages
│
├─ docs/                           GitHub Pages 站点根目录（纯静态、可离线打开）
│  ├─ .nojekyll                    禁用 Jekyll 处理，原样发布静态文件
│  ├─ index.html                   站点首页 / 工具导航
│  ├─ sn_key.html                  SN → KEY 计算器（默认 SN=12345678）
│  ├─ web_flasher.html             WebUSB DFU 刷写页（由构建脚本生成）
│  ├─ dfu_diag.html                STM32 DFU WebUSB 诊断页
│  └─ assets/site.css              首页样式
│
├─ firmware/                       固件镜像与解包资料（不参与 Pages 发布）
│  ├─ v595/                        从 V5 更新器提取的固件
│  │                               （FULL.bin/.hex、All-In-One_V5.bin/.hex、Update.bat、Update2.bat）
│  ├─ v595_archive/                更新器 overlay 完整解包
│  │                               （STM32_Programmer_CLI、驱动、Data_Base、manifest.tsv、FULL.hex 等）
│  └─ easycon_bin.bin              原始 EasyCon .bin 固件（38,588 字节）
│
├─ flasher/                        刷写工具源码与构建脚本（不参与 Pages 发布）
│  ├─ build_web_flasher.py         将 web_flasher/ 源码合并/内联为 docs/web_flasher.html
│  ├─ web_flasher/                 Web 刷写器源码
│  │                               （core.c、core.wasm、app_core.js、app_flash.js、
│  │                                 ui.css、ui_body.html、shell.html、test_core.mjs）
│  └─ winusb_flasher.c             Windows WinUSB DfuSe 刷写工具源码（C / MinGW）
│
└─ scripts/                        固件提取与打包脚本
   ├─ extract_v595_firmware.py     从 V5 固件更新器提取固件（默认输出 firmware/v595）
   ├─ extract_v595_archive.py      解包更新器完整 overlay 归档（默认输出 firmware/v595_archive）
   └─ make_ecfw.py                 将原始 .bin 打包为 EasyCon ECFW v1 容器
```

## 发布到 GitHub Pages

仓库已初始化为 `main` 分支。推送到 GitHub 后任选一种方式启用 Pages：

1. **GitHub Actions（推荐，仓库已附带 `.github/workflows/pages.yml`）**
   - 仓库 `Settings → Pages → Build and deployment → Source` 选择 **GitHub Actions**；
   - 之后每次推送到 `main` 会自动上传 `docs/` 并部署。
2. **分支目录模式（无需 Actions）**
   - `Settings → Pages → Source` 选择 **Deploy from a branch**；
   - Branch 选 `main`，目录选 **`/docs`**，保存即可。

部署后的访问地址：

```
https://<你的用户名>.github.io/<仓库名>/
https://<你的用户名>.github.io/<仓库名>/sn_key.html
https://<你的用户名>.github.io/<仓库名>/web_flasher.html
https://<你的用户名>.github.io/<仓库名>/dfu_diag.html
```

推送示例：

```powershell
git remote add origin https://github.com/<你的用户名>/<仓库名>.git
git push -u origin main
```

> 注意：`docs/` 之外的 `firmware/`（约 72 MB）与 `flasher/`、`scripts/` 不会被 Pages 发布，但会随仓库一起托管在 GitHub 上。

## 本地预览站点

```powershell
python -m http.server 8000 -d docs
# 打开 http://localhost:8000/
```

WebUSB 页面（`web_flasher.html` / `dfu_diag.html`）需要安全上下文（`https://` 或 `localhost`）；GitHub Pages 默认提供 HTTPS。直接 `file://` 双击打开也可以计算 SN→KEY，但 WebUSB 在 `file://` 下不可用或不稳定。

## 常用操作

### SN → KEY 计算

打开 `docs\sn_key.html`（或站点首页），输入屏幕显示的 8 位 SN 即可得到 8 位 KEY。

- 默认示例：SN `12345678` → KEY `11344231`
- 另有示例：SN `25172511` → KEY `32314222`
- 算法（复刻自 `firmware\v595\FULL.bin` 的 `0x08026520`）：
  - SN = `C(3位) B(3位) A(2位)`
  - `V = 126702*C + 702*B − 126*A`
  - 取 `V` 的低 8 位十进制（左侧补 0），逐位替换：
    `0,1,5→1；2,6,7→2；3,8→3；4,9→4`
- 浏览器控制台可调用：`SNKeyCalc.calcKey("12345678")`

### 重新构建 Web 刷写器

```powershell
python flasher\build_web_flasher.py
# 输出: docs\web_flasher.html（单文件自包含，无外部脚本/样式/网络引用）
# 说明: 依赖 flasher\web_flasher\ 下的源码及 core.wasm（由 core.c 经 zig cc 预编译）
```

### 编译 Windows WinUSB 刷写器（MinGW-w64）

```powershell
cd flasher
gcc -O2 -Wall -Wextra -municode -o winusb_flasher.exe winusb_flasher.c ^
    -lsetupapi -lwinusb -lole32
```

用法：`winusb_flasher.exe [options] [firmware.bin]`（默认读取 `firmware.bin`）。编译产物 `flasher/winusb_flasher.exe` 已写入 `.gitignore`。

### 固件提取脚本

```powershell
# 默认在 %USERPROFILE%\Downloads 下查找 V5.9.5*.exe
python scripts\extract_v595_firmware.py                # 输出到 firmware\v595
python scripts\extract_v595_archive.py                 # 输出到 firmware\v595_archive
# 也可显式指定 exe 和输出目录：
python scripts\extract_v595_firmware.py "路径\V5.9.5固件.exe" -o firmware\v595
```

### ECFW 打包

```powershell
python scripts\make_ecfw.py input.bin [output.ecfw]
# 不指定 output 时，生成 <input>_packed.ecfw（当输入名为 firmware.bin 时为 firmware_packed.ecfw）
```

## 变更记录

- 删除了旧的 Python 版 SN/KEY 计算器（`sn_key_calc.py`），仅保留 JS/HTML 页面版本。
- 原根目录散落的文件按功能归类；后进一步按 GitHub Pages 要求把所有可发布页面集中到 `docs/`：
  - `sn_key/sn_key_calc.html` → `docs/sn_key.html`
  - `flasher/web_flasher.html` → `docs/web_flasher.html`（由 `flasher/build_web_flasher.py` 构建，产物 SHA-256 `d17d12ea…1a55`）
  - `flasher/dfu_diag.html` → `docs/dfu_diag.html`
  - 新增 `docs/index.html`、`docs/assets/site.css`、`docs/.nojekyll`
- `flasher/build_web_flasher.py` 的输出路径更新为 `docs/web_flasher.html`。
- `scripts/extract_v595_firmware.py`、`scripts/extract_v595_archive.py` 的默认输出目录改为基于脚本位置定位到 `firmware/` 下。
- 新增 `.github/workflows/pages.yml`、`.gitignore`，并初始化 git 仓库（`main` 分支）。
