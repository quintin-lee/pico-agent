# pico-agent

从 Minefolio 抽取的独立通用 C23 AI Agent 服务，基于 csilk / csilk-ai / cmodel 构建。

定位：**面向个人/团队自建的本地优先 AI 编程助手与对话服务**。提供 SSE 聊天、长期记忆、工具调用（MCP）、技能与任务管理，并保留 JWT/2FA/OAuth 鉴权体系。内置 Codex 风格本地 Coding Agent，支持终端 CLI / 全屏 TUI、Tauri 桌面本地工作台、云端服务 + 本地 Runner 三种运行形态，默认**不**在远程 HTTP 对话中暴露宿主机 Coding 工具。

---

## 一句话总结

> 一份可编译的 C23 代码库 + 可配置的 AI 模型供应商 = 自托管、可扩展、带沙箱与审批的 AI Agent 服务（Web + 桌面 + 命令行）。

---

## 技术栈与架构

| 层 | 技术 / 职责 |
|---|---|
| 语言与构建 | C23（`-std=c23`），CMake ≥ 3.16，Release 默认优化，`-Wall -Wextra -Wpedantic` |
| 基础框架 | csilk（HTTP/应用/中间件/数据库/运行时）、csilk-ai（AI 运行时与技能）、cmodel（模型客户端） |
| 系统依赖 | libcurl、OpenSSL、libuv、nghttp2、llhttp、libyaml、sqlite3 |
| 数据库 | SQLite（WAL），首次启动自动执行 `sql/migrations/sqlite/` 迁移 V001–V019 |
| 身份鉴权 | JWT（签发/刷新/吊销）、2FA（TOTP）、OAuth 状态、设备会话与单次票据 |
| 通信 | HTTP REST + SSE（`/api/ai/chat` 流式对话）、JSON-RPC（`app-server` 模式） |
| 前端 | React 19 + TypeScript + Vite（Web），Tauri v2（桌面壳，与 Web 共用同一份源码） |
| 安全 | `-fstack-protector-strong -D_FORTIFY_SOURCE=2`、bwrap 沙箱（不可用自动降级）、路径逃逸与 `.git` 保护、ExecPolicy 与循环内阻塞式审批 |

代码采用分层架构：`domain/`（领域模型）→ `application/`（用例）→ `infrastructure/`（数据库/仓储）→ `interfaces/http/`（控制器与路由）→ `services/`（AI 服务、记忆、模型、策略、Runner、工具、追踪、工作流）→ `cli/`（命令行与 TUI）。

---

## 依赖

csilk / csilk-ai / cmodel 默认从兄弟仓库查找，路径通过 CMake 缓存变量控制，**不硬编码绝对路径**：

```bash
cmake -S . -B build \
  -DCSILK_ROOT=/path/to/csilk -DCSILK_BUILD_DIR=/path/to/csilk/build \
  -DCSILK_AI_ROOT=/path/to/csilk-ai -DCSILK_AI_BUILD_DIR=/path/to/csilk-ai/build-ai \
  -DCMODEL_ROOT=/path/to/cmodel -DCMODEL_BUILD_DIR=/path/to/cmodel/build/lib
```

系统库：libcurl、OpenSSL、libuv、nghttp2、llhttp、libyaml、sqlite3。

或直接用脚本（会读取上述环境变量）：`./scripts/build.sh`。

---

## 快速开始

### 1. 构建

```bash
./scripts/build.sh
# 产物: build/pico-agent
# config/ 与 sql/ 会随构建复制到 build/
```

### 2. 启动 HTTP/SSE 服务（serve 模式，默认）

```bash
JWT_SECRET='your-strong-random-secret' ./scripts/run.sh
# 或: ./build/pico-agent serve --port 8080 --workers 4
```

服务启动后：

- `GET /healthz` → `{"status":"up","service":"pico-agent"}`
- `POST /api/auth/register`、`POST /api/auth/login` → 获取 JWT
- `POST /api/ai/chat` → SSE 流式对话（需 Bearer Token）
- `/api/ai/sessions`、`/api/ai/memories`、`/api/ai/skills`、`/api/ai/mcp/*`、`/api/ai/traces`、`/api/tasks` → 资源管理

未携带 Token 访问 `/api/*` 返回 401。

### 3. 配置

| 环境变量 | 说明 | 默认值 |
|---|---|---|
| `JWT_SECRET` | **必需**，JWT 签名密钥（不可为默认弱口令） | 无 |
| `PORT` | 监听端口 | `8080` |
| `PICO_AGENT_WORKERS` | 工作线程数（1–16） | `4` |
| `PICO_AGENT_DB_DRIVER` | 数据库驱动 | `sqlite` |
| `PICO_AGENT_DB_DSN` | 数据库连接串 | `./data/pico-agent.db` |
| `PICO_AGENT_READ_TIMEOUT_MS` | SSE 读超时（0=禁用，利于长连接） | `0` |
| `RSA_KEY_PATH` | RSA 私钥路径（留空自动生成） | 无 |
| `CORS_ORIGIN` | 允许的跨域来源（空=通配符） | `*` |
| `AI_CONFIG` | AI 配置文件路径 | `config/ai.json` |

密钥读取同时兼容 `MINEFOLIO_` 前缀，便于复用既有部署环境。模型供应商配置见 `config/ai.json`，工具路由规则示例见 `config/ai_tool_routing.sample.json`。

---

## 运行模式（五种）

单一二进制通过子命令区分运行形态：

| 子命令 | 用途 | 典型场景 |
|---|---|---|
| `serve`（默认） | 启动 HTTP/SSE 服务 | 云端/服务器部署，Web/桌面端连接 |
| `exec` | 无交互单次执行 | CI/脚本自动化，如 `pico-agent exec --cwd /repo --auto "排查并修复构建错误"` |
| `cli` | 交互式 REPL / 全屏 TUI | 本地开发，交互式终端下默认进入全屏 ANSI/termios TUI |
| `app-server` | JSON-RPC sidecar | Tauri 桌面本地代码工作台，配合登录页「本地工作台」 |
| `runner` | 云端 + 本地执行器 | 开发机作为 Runner 绑定云端账号，Web/桌面端驱动本机代码库 |

### 示例

```bash
# 交互式 TUI（全屏，支持流式渲染、滚轮翻页、彩色 Diff、/ 与 @file 补全、PLAN/EDIT/AUTO 模式切换）
./build/pico-agent cli --cwd /path/to/repo

# 非 TTY / 管道回退为行模式 REPL
./build/pico-agent cli --cwd /path/to/repo --plain

# 断点续会
./build/pico-agent cli --cwd /path/to/repo --continue

# 无交互单次执行
./build/pico-agent exec --cwd /path/to/repo --auto "排查并修复构建错误"

# 桌面本地工作台（JSON-RPC sidecar）
./build/pico-agent app-server --cwd /path/to/repo --sandbox workspace-write --approval on-request

# 云端服务 + 本地 Runner
JWT_SECRET='...' ./build/pico-agent serve --port 8080
./build/pico-agent runner --server http://your-server:8080 --token "$JWT" \
  --cwd /path/to/repo --sandbox workspace-write --approval on-request
```

内置 5 个正交 Coding 工具（`read_file` / `list_dir` / `search_files` / `apply_patch` / `shell_exec`），支持路径逃逸与 `.git` 保护、Linux `bwrap` 沙箱（不可用时自动降级并保留进程组超时/取消）、`AGENTS.md` 上下文自动注入、以及长程消息压缩。默认远程 HTTP 对话**不暴露**宿主机 Coding 工具，仅在 `cli` / `exec` / `app-server` / `runner` 四种显式模式下启用。

---

## Web / 桌面端

`web/` 是 React 19 + TypeScript + Vite 单页应用，Web 与 Tauri 桌面端共用同一份源码；`desktop/src-tauri/` 是 Tauri 壳，`frontendDist` 指向 `web/dist`。

```bash
# Web 开发（默认连接 http://localhost:8080，可在登录页或设置中修改，也可用 VITE_API_BASE_URL 覆盖）
cd web && npm install && npm run dev

# Web 构建
cd web && npm run build

# 桌面端：先构建 web，再编译 Tauri 壳
cd desktop/src-tauri && cargo tauri dev
```

### 桌面端独立打包

已开启 Tauri `bundle` 配置并内置全平台图标（PNG / `.ico` / `.icns）与跨平台系统钥匙串条件编译（`linux-native` / `apple-native` / `windows-native`）。

```bash
# 打包当前平台安装包（输出到 desktop/src-tauri/target/release/bundle/）
./scripts/build-desktop.sh

# 指定打包格式或编译期默认后端地址
./scripts/build-desktop.sh --bundles deb,appimage --api-base https://your-server.example.com

# 若暂不安装 Tauri CLI，也可仅编译内嵌前端的单文件 Release 二进制
./scripts/build-desktop.sh --binary-only
```

前置依赖：
- 安装 Tauri v2 CLI：`cargo install tauri-cli --version "^2"` 或 `npm --prefix web install -D @tauri-apps/cli`。
- Linux 系统库：
  - Ubuntu / Debian：`sudo apt install -y libwebkit2gtk-4.1-dev build-essential curl wget file libxdo-dev libssl-dev libayatana-appindicator3-dev librsvg2-dev patchelf`
  - Arch / Manjaro：`sudo pacman -S --needed webkit2gtk-4.1 base-devel curl wget file openssl appmenu-gtk-module libappindicator-gtk3 librsvg patchelf`
- 跨平台构建：Tauri 不支持从 Linux 直接交叉编译 macOS `.dmg`，推送 `v*` 标签或手动触发 [`.github/workflows/desktop-release.yml`](.github/workflows/desktop-release.yml) 即可在 Linux / macOS / Windows 上自动产出全部安装包。

主要前端特性：
- **登录与跨端鉴权**：登录、注册、2FA 验证、可配置服务器地址与连通性检测；Web 端可生成 60s 单次票据并通过 `pico-agent://auth?ticket=...` 深链免密登录桌面端，桌面端也支持手动粘贴票据兑换。
- **设备与设置管理**：查看活跃设备会话并按设备单独下线、退出当前设备或全部设备下线、浅色/深色/跟随系统主题切换，以及管理员在线配置 AI 供应商/模型与连接测试。
- **对话体验**：流式 SSE 响应（支持中止生成）、安全 Markdown 渲染与代码块一键复制、深度思考过程折叠展示、工具调用与记忆引用卡片、多模态图片附件（选择/粘贴/拖拽，最多 3 张）、模型切换、重新生成、编辑重发、历史分页加载与 Markdown 导出。
- **会话管理与增量同步**：侧栏搜索、重命名、内联确认删除、`Ctrl+N`/`Ctrl+B` 快捷键、响应式抽屉；增量同步结合周期性对账、页面不可见暂停与错误退避。

跨端会话共享依赖后端扩展接口（迁移 `V019` 自动应用）：
- `POST /api/auth/login` 传 `device_id` 时返回 `refresh_token` 与 `device_session_id`；
- `POST /api/auth/device-ticket`（已登录）生成 60s 单次票据，桌面端通过 `pico-agent://auth?ticket=...` 深链调用 `POST /api/auth/device-ticket/exchange` 免密登录；
- `POST /api/auth/refresh` 轮换 refresh token；
- `GET /api/auth/devices` / `DELETE /api/auth/devices/:id` 管理与单独吊销设备会话；
- `GET /api/ai/sessions/sync?since=<unix秒>` 与 `GET /api/ai/sessions/:id/messages/sync?after_id=<消息ID>` 做增量同步（对话历史按 `user_id` 天然跨端共享）。

---

## Docker Compose 部署

镜像在构建阶段从固定 git tag 克隆并静态构建 csilk / csilk-ai / cmodel，宿主机无需这些仓库。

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

---

## 数据库与迁移

首次启动自动执行 `sql/migrations/sqlite/` 下的迁移，目前仅支持 SQLite，共 V001–V019：

- V001 初始鉴权表；V002–V007 AI 核心、会话摘要、思考过程、工具调用、追踪级联、消费过 nonce；
- V008 MCP 服务器；V009 AI 技能；V010 异步任务；V011 用户管理；V012–V015 用户记忆与生命周期/引用/衰减合并；
- V016 用户刷新令牌；V017 OAuth 状态与 TOTP；V018 运行时实例；V019 认证设备票据（跨端会话共享）。

已剥离 Minefolio 的账本/财务/市场表，保留最小鉴权 + AI 集合。

---

## 与 Minefolio 的差异

`pico-agent` 是从 Minefolio 解耦而来的独立通用 Agent 服务，与 Minefolio 的主要差异：

- 去掉账本钩子、市场/新闻/调度器、实例守卫、CSRF、静态资源与 OpenAPI 规格；
- 保留鉴权、AI 运行时、SSE 与任务管理器；
- 剥离账本/财务/市场表，数据库迁移仅含鉴权与 AI 相关表；
- 新增 `exec` / `cli` / `app-server` / `runner` 四种本地代理运行模式与全屏 TUI；
- 新增 Web + Tauri 桌面客户端与跨端会话增量同步。

---

## 许可证

请参阅项目根目录下的 `LICENSE` 文件。
