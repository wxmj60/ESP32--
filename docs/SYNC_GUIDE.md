# README 更新与 GitHub 同步说明

本仓库 `https://github.com/wxmj60/ESP32--.git` 收录两个 ESP32-S3 项目：

| 目录 | 项目 | 说明文件 |
|---|---|---|
| 仓库根目录 | FY-4B 风云卫星云图时钟（PlatformIO） | `README.md`、`docs/ARCHIVE.md` |
| `esp32-print-bridge/` | ESP32 Print USB2Wireless 无线打印机桥（DJ2130，ESP-IDF） | `esp32-print-bridge/README.md`、`esp32-print-bridge/ARCHIVE.md` |

---

## 1. 更新 README 时的检查清单

改动固件功能、接线、按键规则、数据源、分区或串口命令后，按下面顺序同步文档：

1. **根 `README.md`**：特性一览、硬件接线、BOOT/回放行为、数据源与更新、存储与分区、编译烧录与调试、目录结构、已知限制。
2. **`docs/ARCHIVE.md`**：追加本次开发时间线、技术决策、排障记录与验证结果（只追加，不覆盖历史）。
3. **子项目文档**：若改动打印桥，同步 `esp32-print-bridge/README.md` 与 `esp32-print-bridge/ARCHIVE.md`（版本发布还需更新 `release/<版本>/manifest.json`）。
4. **图片**：设备导出/预览图统一放 `docs/images/`。注意 `.gitignore` 忽略根目录的 `export_*.png`、`preview_*.png`、`diag_*.png`、`overlay_*.png`，只有 `docs/images/*.png` 被强制保留。
5. **勿入仓内容**：`secrets.h`、`.pio/`、`esp32-print-bridge/build/`、`*.rgb`/`*.raw`、含明文 WiFi 凭据的 Windows WLAN XML、临时诊断日志与抓包文件。`*.bin` 默认忽略，仅 `esp32-print-bridge/release/**/*.bin` 例外放行。

### 提交前敏感信息自检

```bash
cd C:/Users/MJ/WorkBuddy/2026-12-27-17-58-54/fy4_clock
git add -A
git grep --cached -niE "ghp_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|<keyMaterial>|TP-LINK_[A-Z0-9]+" \
  -- ':!*.bin' ':!*.pdf' ':!*.png' ':!docs/SYNC_GUIDE.md'
```

无输出即可提交。

---

## 2. 本机 Git 环境

| 项 | 当前值 |
|---|---|
| 仓库 | `origin = https://github.com/wxmj60/ESP32--.git` |
| 分支 | `main`（跟踪 `origin/main`） |
| 提交身份（仓库级） | `Maji <wxmj60@gmail.com>` |
| 全局代理 | `http://127.0.0.1:49783`（**已失效**，需按第 3 节处理） |

仓库级身份已写入 `.git/config`，不影响其他项目。远端无协作时可用 `git commit --amend --no-edit --reset-author` 修正作者，再 `git push --force-with-lease origin main`。

---

## 3. 标准同步流程

### 3.1 先修正失效的系统代理（一次性）

```bash
git config --global http.proxy http://127.0.0.1:64603
```

代理端口会随本机网络环境变化；若推送报 `Failed to connect to ... over proxy`，用 `echo $HTTPS_PROXY` 查看当前端口并替换。也可直接清除该项走环境变量代理：

```bash
git config --global --unset http.proxy
```

### 3.2 常规提交与推送（已在本机登录或配置凭据助手时）

```bash
cd C:/Users/MJ/WorkBuddy/2026-12-27-17-58-54/fy4_clock
git status --short
git add -A
git commit -m "Update README ..."
git push origin main
```

若远端已有其他人提交，先 `git pull --rebase origin main` 再推送。

### 3.3 使用一次性 PAT 推送（未保存凭据时）

在 GitHub → Settings → Developer settings → Personal access tokens 生成短期令牌（Classic 勾 `public_repo`，或 Fine-grained 仅授权 `ESP32--` 的 `Contents: Read and write`），然后临时注入，不写入任何配置文件：

```bash
TOKEN="粘贴一次性PAT"
AUTH=$(python -c "import base64,sys; print(base64.b64encode(('wxmj60:'+sys.argv[1]).encode()).decode())" "$TOKEN")
git -c credential.helper= -c http.extraHeader="AUTHORIZATION: basic $AUTH" push origin main
```

推送成功后立即在 GitHub 删除该令牌。切勿把 PAT 写进 README、脚本、`mcp.json` 或项目日志。

---

## 4. 推送后核验

```bash
git status --short                                    # 应为空
git log -1 --format="%h %an <%ae> %s"                 # 作者应为 Maji
git ls-remote origin refs/heads/main                  # SHA 应与本地 HEAD 一致
```

网页核验：`https://github.com/wxmj60/ESP32--`；只需核对 README 内容、图片链接与 `esp32-print-bridge/` 目录。

---

## 5. 常见问题

| 现象 | 原因 | 处理 |
|---|---|---|
| `Failed to connect to github.com:443 over proxy 127.0.0.1:49783` | 全局代理端口失效 | 按 3.1 更新 `http.proxy` |
| `403 / Authentication failed` | PAT 过期、权限不足或已撤销 | 重新生成一次性 PAT（3.3） |
| `! [rejected] main -> main (fetch first)` | 远端领先本地 | `git pull --rebase origin main` 后重推 |
| 图片在 GitHub 不显示 | 图片放在根目录被 `.gitignore` 忽略 | 移到 `docs/images/` 并使用相对路径 |
| 固件 `.bin` 未上传 | 被 `*.bin` 规则忽略 | 放入 `esp32-print-bridge/release/<版本>/`（已有例外规则），或 `git add -f` |
| 提交作者显示为临时身份 | 用了全局默认配置 | 确认 `git config --local user.name/email` 为 `Maji <wxmj60@gmail.com>`，再 amend + force-with-lease |
