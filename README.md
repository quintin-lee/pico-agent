# pico-agent

从 Minefolio 抽取的独立通用 C23 AI Agent 服务，基于 csilk / csilk-ai / cmod 构建。
提供 SSE 聊天、长期记忆、工具调用（MCP）、技能与任务管理，并保留 JWT/2FA/OAuth 鉴权体系。

## 依赖

- CMake ≥ 3.16、C23 编译器
- csilk、csilk-ai、cmod（默认从兄弟仓库 `../csilk`、`../csilk-ai`、`../cmod` 查找）
- 系统库：libcurl、OpenSSL、libuv、nghttp2、llhttp、libyaml、sqlite3

依赖路径通过 CMake 缓存变量控制，不硬编码绝对路径：

```bash
cmake -S . -B build \
  -DCSILK_ROOT=/path/to/csilk -DCSILK_BUILD_DIR=/path/to/csilk/build \
  -DCSILK_AI_ROOT=/path/to/csilk-ai -DCSILK_AI_BUILD_DIR=/path/to/csilk-ai/build-ai \
  -DCMODEL_ROOT=/path/to/cmod -DCMODEL_BUILD_DIR=/path/to/cmod/build/lib
```

或直接用脚本：`./scripts/build.sh`。

## 配置

| 环境变量 | 说明 | 默认值 |
| --- | --- | --- |
| `JWT_SECRET` | **必需**，JWT 签名密钥（不可为默认弱口令） | 无 |
| `PORT` | 监听端口 | `8080` |
| `PICO_AGENT_WORKERS` | 工作线程数（1–16） | `4` |
| `PICO_AGENT_DB_DRIVER` | 数据库驱动 | `sqlite` |
| `PICO_AGENT_DB_DSN` | 数据库连接串 | `./data/pico-agent.db` |
| `PICO_AGENT_READ_TIMEOUT_MS` | 读超时（0=禁用，利于长 SSE） | `0` |
| `RSA_KEY_PATH` | RSA 私钥路径（留空自动生成） | 无 |
| `CORS_ORIGIN` | 允许的跨域来源 | `*` |
| `AI_CONFIG` | AI 配置文件路径 | `config/ai.json` |

说明：密钥读取同时兼容 `MINEFOLIO_` 前缀（便于复用既有部署环境）。
模型服务商配置见 `config/ai.json`，工具路由规则示例见 `config/ai_tool_routing.sample.json`。

## 启动

```bash
JWT_SECRET='your-strong-random-secret' ./scripts/run.sh
```

服务启动后：

- `GET /healthz` → `{"status":"up","service":"pico-agent"}`
- `POST /api/auth/register`、`POST /api/auth/login` → 获取 JWT
- `POST /api/ai/chat` → SSE 流式对话（需 Bearer Token）
- `/api/ai/sessions`、`/api/ai/memories`、`/api/ai/skills`、`/api/ai/mcp/*`、`/api/ai/traces`、`/api/tasks` → 资源管理

未携带 Token 访问 `/api/*` 返回 401。

## 数据库

首次启动自动执行 `sql/migrations/sqlite/` 下的迁移（最小集合，仅含鉴权与 AI 相关表，
已剥离 Minefolio 的账本/财务/市场表）。目前仅支持 SQLite。

## 构建产物

`build/pico-agent` 为可执行文件；`config/` 与 `sql/` 会在构建时复制到 `build/`。

## Docker Compose 部署

镜像在构建阶段从固定 git tag 克隆并静态构建 csilk / csilk-ai / cmod，宿主机无需这些仓库。

```bash
cp .env.example .env
# 编辑 .env，设置强随机 JWT_SECRET（例如 openssl rand -hex 32）
docker compose up -d --build
curl http://localhost:8080/healthz
```

- 端口：`HOST_PORT`（默认 8080）映射到容器 8080。
- 数据：SQLite 数据库位于命名卷 `pico-agent-data` 的 `/app/data/pico-agent.db`。
- 配置：`config/ai.json` 以只读方式挂载，可在宿主机修改模型配置后重启容器生效。
- 其余环境变量见 `.env.example`；容器内保留鉴权，`JWT_SECRET` 必需。
- 健康检查：`GET /healthz`。

## Web / 桌面端

`web/` 是 React + TypeScript + Vite 单页应用，Web 与 Tauri 桌面端共用同一份源码；
`desktop/src-tauri/` 是 Tauri 壳，`frontendDist` 指向 `web/dist`。

```bash
# Web 开发（默认连接 http://localhost:8080，可在登录页或设置中修改，也可用 VITE_API_BASE_URL 覆盖）
cd web && npm install && npm run dev

# Web 构建
cd web && npm run build

# 桌面端：先构建 web，再编译 Tauri 壳
cd desktop/src-tauri && cargo tauri dev
```

### 桌面端独立打包

已开启 Tauri `bundle` 配置并内置全平台图标（PNG / `.ico` / `.icns`）与跨平台系统钥匙串条件编译（`linux-native` / `apple-native` / `windows-native`）。

```bash
# 打包当前平台安装包（输出到 desktop/src-tauri/target/release/bundle/）
./scripts/build-desktop.sh

# 指定打包格式或编译期默认后端地址
./scripts/build-desktop.sh --bundles deb,appimage --api-base https://your-server.example.com

# 若暂不安装 Tauri CLI，也可仅编译内嵌前端的单文件 Release 二进制
./scripts/build-desktop.sh --binary-only
```

前置依赖：

- 安装 Tauri v2 CLI（任选其一）：`cargo install tauri-cli --version "^2"` 或 `npm --prefix web install -D @tauri-apps/cli`。
- Linux 系统库：
  - Ubuntu / Debian：`sudo apt install -y libwebkit2gtk-4.1-dev build-essential curl wget file libxdo-dev libssl-dev libayatana-appindicator3-dev librsvg2-dev patchelf`
  - Arch / Manjaro：`sudo pacman -S --needed webkit2gtk-4.1 base-devel curl wget file openssl appmenu-gtk-module libappindicator-gtk3 librsvg patchelf`
- 跨平台构建：Tauri 不支持从 Linux 直接交叉编译 macOS `.dmg`，推送 `v*` 标签或手动触发 [.github/workflows/desktop-release.yml](.github/workflows/desktop-release.yml) 即可在 Linux / macOS / Windows 上自动产出全部安装包。

主要特性：

- **登录与跨端鉴权**：支持登录、注册、2FA 验证、可配置服务器地址与连通性检测；Web 端可生成 60s 单次票据并通过 `pico-agent://auth?ticket=...` 深链免密登录桌面端，桌面端也支持手动粘贴票据兑换。
- **设备与设置管理**：支持查看活跃设备会话并按设备单独下线、退出当前设备或全部设备下线、浅色/深色/跟随系统主题切换，以及管理员在线配置 AI 供应商/模型与连接测试。
- **对话体验**：流式 SSE 响应（支持中止生成）、安全 Markdown 渲染与代码块一键复制、深度思考过程折叠展示、工具调用与记忆引用卡片、多模态图片附件（选择/粘贴/拖拽，最多 3 张）、模型切换、重新生成、编辑重发、历史分页加载与 Markdown 导出。
- **会话管理与增量同步**：侧栏搜索、重命名、内联确认删除、`Ctrl+N`/`Ctrl+B` 快捷键、响应式抽屉；增量同步结合周期性对账、页面不可见暂停与错误退避。
- **桌面端加固**：冷启动/热启动深链票据缓冲与 URL 解码、窗口最小尺寸与居中、256×256 应用图标；令牌优先存系统钥匙串，无 Secret Service 的 Linux 环境自动降级为 `0600` 权限本地文件。

跨端会话共享依赖后端扩展接口（迁移 `V019` 自动应用）：

- `POST /api/auth/login` 传 `device_id` 时返回 `refresh_token` 与 `device_session_id`；
- `POST /api/auth/device-ticket`（已登录）生成 60s 单次票据，桌面端通过
  `pico-agent://auth?ticket=...` 深链调用 `POST /api/auth/device-ticket/exchange` 免密登录；
- `POST /api/auth/refresh` 轮换 refresh token；
- `GET /api/auth/devices` / `DELETE /api/auth/devices/:id` 管理与单独吊销设备会话；
- `GET /api/ai/sessions/sync?since=<unix秒>` 与
  `GET /api/ai/sessions/:id/messages/sync?after_id=<消息ID>` 做增量同步（对话历史按 `user_id` 天然跨端共享）。

## Codex 类 Coding Agent 三种运行形态

`pico-agent` 内置 5 个正交 Coding 工具（`read_file` / `list_dir` / `search_files` / `apply_patch` / `shell_exec`），支持路径逃逸与 `.git` 保护、Linux `bwrap` 沙箱（不可用时自动降级并保留进程组超时/取消）、`AGENTS.md` 上下文自动注入、ExecPolicy 与循环内阻塞式审批、以及长程消息压缩。默认远程 HTTP 对话**不暴露**宿主机 Coding 工具，仅在以下三种显式模式下启用：

1. **终端 CLI / 全屏 TUI / 无头执行（`cli` / `exec`）**：无需 `JWT_SECRET` 或 SQLite，读取 `config/ai.json`、`~/.pico-agent/ai.json` 或可执行文件同级 `config/ai.json`。在交互式终端下 `pico-agent cli` 默认进入全屏 ANSI/termios TUI（支持流式渲染、增强 Markdown、滚轮/`PgUp`/`PgDn` 滚动、彩色 Diff、内联键盘审批弹窗、`/` 与 `@file` Tab 补全、多行输入/括号粘贴、`Shift+Tab` 切换 `PLAN`/`EDIT`/`AUTO` 模式、`!cmd` Shell 直通、`Ctrl+O` 折叠/展开输出、以及会话自动持久化/恢复与 `/undo` 回滚）；非 TTY 或加 `--plain` 自动回退为行模式 REPL。
   ```bash
   ./build/pico-agent exec --cwd /path/to/repo --auto "排查并修复构建错误"
   ./build/pico-agent cli --cwd /path/to/repo
   ./build/pico-agent cli --cwd /path/to/repo --continue
   ./build/pico-agent cli --cwd /path/to/repo --plain
   ```
2. **Tauri 桌面本地代码工作台（`app-server` JSON-RPC sidecar）**：
   ```bash
   ./build/pico-agent app-server --cwd /path/to/repo --sandbox workspace-write --approval on-request
   ```
   桌面端可直接从登录页或主界面点击「本地工作台」，支持目录切换、沙箱/审批策略调整、实时终端输出、Diff 审阅抽屉与内联审批卡片。
3. **云端服务 + 本地 Runner（`serve` + `runner`）**：
   ```bash
   # 云端启动 HTTP/SSE 服务
   JWT_SECRET='your-strong-random-secret' ./build/pico-agent serve --port 8080

   # 开发机启动本地执行器（绑定当前账号，工具仅在本地工作区内执行）
   ./build/pico-agent runner --server http://your-server:8080 --token "$JWT" --cwd /path/to/repo --sandbox workspace-write --approval on-request
   ```
   在 Web / 桌面端聊天页顶栏「本地执行器」下拉框选择在线 Runner 即可驱动本机代码库，并在对话流中实时查看终端输出、Diff 与进行在线审批。
