---
title: FluffOS 与 MudOS、LDMud、DGD 对比 —— 驱动选型与 MudOS 迁移指南
sidebar_label: 驱动对比与 MudOS 迁移
slug: /mudos-migration
description: 系统对比 FluffOS、MudOS、LDMud 与 DGD 四大 LPMUD 驱动，并提供从传统 MudOS 或旧版 FluffOS（v2017/v2019）升级到最新 master 的完整迁移清单。
keywords:
  - FluffOS 与 MudOS 区别
  - MudOS 迁移 FluffOS
  - FluffOS 升级指南
  - LPMUD 驱动对比
  - FluffOS vs LDMud
  - FluffOS vs DGD
  - LPC 驱动
  - FluffOS WebAssembly
---

# FluffOS 与 MudOS、LDMud、DGD 对比

如果你正在开发新的文字网游（MUD），或者接手了一套历史 **MudOS** 代码库，目前应当直接以 **FluffOS (`master`)** 作为目标驱动。FluffOS 在保持与 MudOS mudlib 兼容的同时，原生补齐了 UTF-8、WebSocket / TLS、协程 `async`/`await`、在线热更新、内置 DAP 调试器（支持 `lpcdbg` 与 VS Code 等客户端）以及浏览器 WebAssembly 编译能力。

本文结合入门术语表 [MudOS、LPMUD 与 LPC](/lpmud)，给出主流 LPMUD 驱动的横向对比，以及从 MudOS 或早期 FluffOS（`v2017`–`v2019`）迁移到当前 `master` 的实操清单。

## 主流 LPMUD 驱动对比

| 维度 | **FluffOS (`master`)** | **MudOS（历史版本）** | **LDMud** | **DGD（Dworkin's Generic Driver）** |
|---|---|---|---|---|
| **维护状态** | 活跃维护（`v2025.*` / `v2026.*`、`master`） | 自 1990 年代末 / 2000 年初已停止维护 | 活跃维护（独立 Amylaar 分支） | 活跃维护（极简 / 状态持久化优先） |
| **LPC 谱系与库兼容** | **MudOS** 直接后继：兼容东方故事Ⅱ (ES2)、侠客行 (XKX)、泥潭 (NT)、风云 (FY)、书剑、Dead Souls、Lima、Discworld | 原始 1990 年代实现，在现代编译器上难以直接编译 | Amylaar / 3.2 谱系（依赖 `driver_hook`，efun 与 MudOS 不同） | 极简方言与显式持久化（`dump_state`），无法直接跑 MudOS mudlib |
| **编码与中文支持** | 原生 **UTF-8**、`widecharwidth`，配合 `gbk2utf8` 顺畅处理中文全角与多字节字符 | 仅依赖早期 8-bit/GBK hack，现代终端易乱码或截断 | 支持 UTF-8，但字符串模型与 MudOS 体系不同 | 偏字节与极简核心，编码与文本层需由 mudlib 自行实现 |
| **现代网络协议** | 原生 **Telnet**、**WebSocket**、**TLS/SSL**、GMCP、MXP | 仅明文 Telnet | Telnet、TLS 等 | 偏底层二进制/Telnet 端口 |
| **异步与数据库** | 原生 **`async`/`await`**、一等 Promise、异步数据库与外部命令 | 同步阻塞或零散回调 | Callout / ERQ 外部守护进程 | 单线程原子化提交 |
| **在线热更新** | 编译期依赖追踪（`inherit_program`/`include_file`）+ `recompile_object()` 原地热更新主对象及克隆体（保留变量状态） | 仅手动 `update`，容易遗留旧父对象引用 | 需在 mudlib 内自行维护热更逻辑 | 原生状态转储与升级机制 |
| **浏览器 WebAssembly** | 官方支持 **Emscripten WASM** 目标与 `jsbridge` | 不支持 | 非标准支持 | 非标准支持 |
| **开发工具链** | `fluffos-vscode`（语法、格式化、LSP）、内置 DAP 调试器与 `lpcdbg`、`lpcshell`、clang 风格诊断 | 无 | 社区工具 | 自定义工具 |

## 什么时候该选 FluffOS？

只要符合以下任一场景，直接选 **FluffOS**：

1. **你要恢复、运营或二次开发 MudOS 系代码库。** 中文武侠主流引擎（东方故事Ⅱ、侠客行、泥潭、风云、书剑、笑傲江湖、西游记等）以及 Dead Souls、Lima、Discworld、TMI-2、Nightmare 等英文库全部属于 MudOS / FluffOS API 家族。
2. **你需要开箱即用的现代接入方式。** 内置 [WebSocket 支持](/concepts/general/websocket) 与 [TLS/SSL](/concepts/general/tls) 让网页端和加密客户端直接连入驱动，不再需要外部 `stunnel` / `wsproxy` 中转层。
3. **你需要现代 LPC 开发效率。** 当前 `master` 提供 clang 风格 [编译诊断](/lpc/diagnostics)、原生 [`async`/`await`](/concepts/general/async)、[在线热更新](/concepts/general/hot_reload)、[DAP 断点调试](/concepts/general/debugger) 与 [WebAssembly 网页运行能力](/build-wasm)（可在 [mudlibs.fluffos.info](https://mudlibs.fluffos.info/zh/) 直接体验 285+ 个可玩示例）。

仅当代码库本来就是为 Amylaar/LDMud hook 编写时才选 **LDMud**；只有专门追求显式持久化内核架构时才选 **DGD**。

## 从 MudOS / FluffOS v2017–v2019 迁移到 `master` 清单

建议按下面顺序把旧 MudOS 或早期 FluffOS 项目迁到最新驱动：

### 1. 直接切到 `master`（不要停留在 `v2017`）

按 [从源码构建](/build) 编译当前 `master`（或直接使用官方镜像 `ghcr.io/fluffos/fluffos:master`）。`v2017` 分支已停止支持，缺少现代编译报错提示、UTF-8 稳定性与安全修复，先升旧分支再升新版只会多做一次重复适配。

### 2. 用新驱动生成干净配置

不要直接沿用几十年前的 `MudOS` 配置文件或 `testsuite/etc/config.test`。先生成一份新配置模板，再对照 [运行时配置参考](/driver/config) 填入项目路径与端口：

```bash
./driver --generate-config > config.ini
```

逐项核对 `mudlib directory`、`master file`、`include directories` 以及 Telnet/WebSocket 端口，确认工作目录与配置路径一致后再启动测试。

### 3. 全量将源码转码为 UTF-8

历史中文 Mudlib 绝大多数是 `GBK` / `GB2312` / `BIG5` 编码，在现代系统和网页终端下极易出现引号吞字符、半个汉字截断等错误。建议参考 [生态文档](/ecosystem) 中提到的 [fluffos/gbk2utf8](https://github.com/fluffos/gbk2utf8) 一次性完成转码并统一清理异常换行与控制字符。

### 4. 修复编译期报错与严格 LPC 语法检查

现代 FluffOS 对类型和语法的检查比旧 MudOS 更严谨，会给出精确的 `file:line:column` 位置信息。遇到启动加载报错时，可对照 [编译诊断](/lpc/diagnostics) 与 [LPC 语言参考](/lpc/) 逐一修正：

- **返回类型与函数原型：** 确保返回值与声明的返回类型匹配（`void` 函数不能 `return 表达式`，非 `void` 函数中的空 `return;` 会告警）。
- **过时 efun 与参数校验：** 将报错的旧 efun 与参数对照 [efun 文档](/efun/) 和 [apply 文档](/apply/) 调整，或统一在 `simul_efun` 中封装兼容层。
- **扩展名解析：** FluffOS 同时兼容 `.lpc` 与 `.c` 源文件（无扩展名时优先解析 `.lpc`），详情见 [源文件与对象名](/lpc/source-files)。

### 5. 渐进接入现代能力

Mudlib 顺利启动并跑通登录/战斗回归测试后，即可按需升级体验：

- 通过 [WebSocket](/concepts/general/websocket) 与 [TLS](/concepts/general/tls) 提供网页与加密直连
- 用 [`async`/`await`](/concepts/general/async) 替代阻塞式数据库或外部进程查询
- 接入 [在线热更新](/concepts/general/hot_reload)、[DAP 断点调试](/concepts/general/debugger) 与 [开发环境](/lpc/dev-environment)
- 借助 [构建 WebAssembly 版本](/build-wasm) 与 [WASM 指南](/driver/wasm) 将游戏直接发布为纯静态网页版

如果使用 Claude Code、Gemini CLI 或 Codex 协助迁移或开发游戏，可将 AI 助手指向 [`/llm`](/llm)，并在 Mudlib 根目录放置 [`/mudlib-agents`](/mudlib-agents) 模板。

## 开发者常见问题

**FluffOS 能直接运行以前 MudOS 的 mudlib 吗？**
绝大多数情况只需微调配置文件和少量陈旧 LPC 写法即可运行。MudOS 的核心 efun、apply 与对象模型都得以保留，现代编译器只会在原本容易静默出错的地方给出清晰告警。

**旧的 MudOS 或 FluffOS v2017/v2019 项目需要先升级到中间版本再升 `master` 吗？**
不需要，直接迁移到最新 `master` 即可。跳过中间历史分支不仅省工，还能立刻获得精准的诊断定位与 UTF-8 支持。

**LDMud 的 mudlib 能不改代码直接跑在 FluffOS 上吗？**
通常不能。两者在 `driver_hook` 与部分 efun 设计上分道扬镳（例如 `ldmuddev/lp245` 依赖 `set_driver_hook`）；但更早的原生 `LPmud 2.4.5` 等分叉前代码只需轻量适配层即可运行在 FluffOS 上。

**能把自己的 mudlib 编译成别人打开网页就能玩的 WASM 版本吗？**
可以。使用 Emscripten 工具链按 [构建 WebAssembly 版本](/build-wasm) 和 [WASM 指南](/driver/wasm) 并运行 `pack-mudlib.sh`，将 mudlib 目录打包为内存文件系统镜像（`mudlib.data` / `mudlib.js`），与 `fluffos.js` / `fluffos.wasm` 一起部署在纯静态站点上。
