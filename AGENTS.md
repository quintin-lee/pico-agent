# AGENTS.md — pico-agent 工程约束

本文件仅用于引导与约束 AI Agent，不包含完整功能说明（详见 `README.md`）。

## 1. 项目形态与目录边界

单二进制 C23 后端（`serve` / `cli` / `exec` / `app-server` / `runner` / `mcp-server`）+ React 19/TS/Vite 前端（`web/`）+ Tauri v2 桌面壳（`desktop/src-tauri/`）。

- `src/domain/`：领域实体与仓储接口，**禁止反向依赖** `infrastructure/`、`interfaces/`、`cli/`。
- `src/application/`：用例编排（`ai` / `auth` / `mcp` / `notification` / `skill` / `task`）。
- `src/infrastructure/`：SQLite 仓储实现与数据库守卫。
- `src/interfaces/http/` & `src/middlewares/`：HTTP/SSE/MCP/Runner 控制器与中间件。
- `src/services/ai/`：AI 运行时、coding 工具、沙箱/ExecPolicy、子代理、记忆、模型、追踪与工作流。
- `src/cli/`：CLI 子命令、TUI、配置、会话、`app-server`、`mcp-server`、`runner`。
- `src/common/` & `src/config/`：通用基础模块、DB/JWT/SSE/HTTP 安全与密钥配置。
- `web/src/`：Web 与 Tauri 共用的前端代码（`web/dist/` 直接作为桌面端 `frontendDist`）。
- `desktop/src-tauri/`：Tauri 壳、系统能力与 `app-server` sidecar 桥接。
- `sql/migrations/sqlite/`：顺序 SQLite 迁移脚本（当前至 `V019`）。

## 2. 安全与架构硬约束

- **远程 / 本地安全边界**：默认远程 HTTP 聊天 API（`serve`）**禁止**暴露宿主机 coding 工具；仅允许在显式本地模式（`cli`、`exec`、`resume`、`fork`、`review`、`mcp-server`、`app-server`、`runner`）启用。
- **沙箱与信任不可降级**：不得绕过或削弱 `bwrap`/Landlock 隔离、`.git`/worktree 写保护、`.pico-agent`/`.codex`/`.agents` 只读挂载、ExecPolicy 规则校验以及 untrusted workspace 限制。
- **密钥与敏感文件**：禁止向仓库写入或提交真实密钥、`.env`、`data/*.db` 或明文 `config/ai.json` 的 `api_key`（应使用 `${ENV_VAR}` 或 `AI_API_KEY`）；`auth.json` 保持 `0600` 权限；`serve` 禁止空/弱 `JWT_SECRET`。
- **数据库迁移只增不改**：禁止修改已有的 `sql/migrations/sqlite/V001..V019` 文件；表结构变更必须新增下一个版本号迁移文件（`V020__*.sql` 起）。
- **模块内聚与私有边界**：避免把新逻辑继续堆入大文件；复杂模块沿用现有拆分惯例，用 `*_internal.h` / `*_priv.h` / `*_shared.h` 隔离内部符号。

## 3. 编码与变更规范

- **C23 严格告警**：后端使用 `-std=c23`，必须保持 `-Wall -Wextra -Wpedantic -Wformat -Wformat-security -D_FORTIFY_SOURCE=2` 零新增告警。
- **内存与取消安全**：涉及堆分配、字符串解析、文件/进程句柄、多线程或流式回调时，确保错误路径资源释放无泄漏、避免裸指针悬空，并正确传播取消状态。
- **依赖路径解耦**：`CMakeLists.txt` 通过 `file(GLOB_RECURSE ... CONFIGURE_DEPENDS)` 收集 `src/*.c`，通过 `cmake/Find*.cmake` 查找 `csilk` / `csilk-ai` / `cmodel`；禁止硬编码本地依赖绝对路径。
- **跨端协议同步**：改动 HTTP API、SSE 事件或 `app-server` JSON-RPC 协议时，同步检查并更新 `web/src/api/types.ts`、`web/src/coding/localAgent.ts` 及 `desktop/src-tauri/src/`。
- **工作区卫生**：切勿回滚、删除或覆盖与当前任务无关的未提交改动；不直接编辑 `build/`、`data/`、`web/dist/`、`desktop/src-tauri/target/` 等产物目录。

## 4. 构建与验证（按改动面执行）

`tests/e2e/verify_*.sh` 会直接链接 `build/CMakeFiles/pico-agent.dir/src/*.o` 编译运行单测，**运行测试前必须先构建**。

- **后端构建**：`./scripts/build.sh`
- **内存安全检查（改动内存/并发/解析核心时）**：
  - `PICO_SANITIZE=ON ./scripts/build.sh`
  - `ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ./tests/e2e/verify_<target>.sh`
  - 测完恢复默认构建：`PICO_SANITIZE=OFF ./scripts/build.sh`
- **按受影响范围运行对应校验脚本**：
  - TUI / CLI：`./tests/e2e/verify_tui.sh`
  - Coding 核心 / 工具 / 沙箱 / 策略 / 配置：`./tests/e2e/verify_coding_core.sh`
  - 子代理：`./tests/e2e/verify_subagent.sh`
  - 上下文压缩：`./tests/e2e/verify_compact.sh`
  - 快速工具（outline / patch / checks）：`./tests/e2e/verify_fast_tools.sh`
  - Codex parity：`./tests/e2e/verify_codex_parity.sh`
  - Desktop `app-server`：`./tests/e2e/verify_app_server.sh`
  - Runner：`./tests/e2e/verify_runner.sh`
- **前端校验**：`cd web && npm run build`（包含 `tsc --noEmit`）
- **桌面端校验**：`cd desktop/src-tauri && cargo check`

## 5. Git 与交付约束

- 提交信息遵循既有 Conventional Commits 风格（如 `feat(scope): ...`、`fix(scope): ...`、`refactor(scope): ...`）。
- 未经用户明确要求，不擅自执行 `git commit`、`git push` 或破坏性 git 操作。
- 交付结果时如实说明已运行的构建/测试命令及未覆盖项，不虚报通过。
