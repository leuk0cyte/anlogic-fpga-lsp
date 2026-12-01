# 公开发布流程（release 分支）—— 内部

> 本文件是**内部文档**，不随公开仓库发布（`export-ignore`）。
> 内部风险评估见 [license-risk-assessment.md](license-risk-assessment.md)（同样不公开）。

## 目录/分支模型

| 位置 | 用途 | 能否公开 |
| --- | --- | --- |
| `Y:\fpga-lsp-cpp`（分支 `main`） | 日常开发，含真实企业工程语料与 `doc/audit` 原始转储 | ❌ **永不公开** |
| `Y:\fpga-lsp-cpp\.agents\worktrees\release`（分支 `release`） | 公开版本的唯一来源 | ✅ 清理后可公开 |
| 远端 `origin`（`git@github.com:leuk0cyte/fpga-lsp-cpp.git`） | 目前只推 `main` | 暂缓推送 |

`release` 是 `git worktree add` 出来的独立检出，与 `main` 共享 `.git` 但**检出内容不同**。

## 为什么必须两个分支

`main` 里有公司所有的真实工程（`tests/gate-corpus/corpus_alpha`：`DHC` 版权头、员工工号、
额定 1100 A 过流保护参数），并把它们当测试输入用。公开侧一旦包含这些字节就是侵权 +
泄露商业秘密。物理隔离（独立 worktree）+ 分支隔离（各自 `.gitignore`）是最省心、
也不牺牲日常开发效率的做法：

* `main`：继续用 `Y:\corpus_alpha` 等真实工程做回归，`doc/audit` 原始转储照常保留；
* `release`：**从不**包含这些路径，测试改用合成语料（见下）。

## 当前 release 状态（2026-11-26）

| 项 | 状态 |
| --- | --- |
| 分支已建，从 `main@5afa5da` 分出 | ✅ |
| 347 个泄漏路径从索引移除（语料/报告夹具/golden/审计/风险评估） | ✅ `31c2de0` |
| `.gitignore` 追加 release 专属规则（这些路径在本分支永不跟踪） | ✅ |
| `.gitattributes`：export-ignore + LF 归一 + linguist | ✅ `d696962` |
| 工作树里残留的**未跟踪**泄漏文件已物理删除 | ✅（`git worktree add` 会把 main 的未跟踪文件一起复制过来，这是个陷阱） |
| 全树泄漏扫描（内部工程名 / 内部路径 / 主机名 / 账号名；词表见 `tools/audit/sanitize_public.py`） | ⚠️ **还剩 `src/`+`doc/`+`tests/` 里的文字引用**，见下一节 |
| out-of-tree 构建（`Y:\rel-build-dev`）+ `ctest` | ✅ **71/71**（含 TD 相关测试，见下方"意外好消息"） |

### 构建必须 out-of-tree（重要）

`release` 检出路径很长（`Y:.agents\worktrees\release`），`lint_dump` 那条链接命令
（几十个 `/WHOLEARCHIVE:`）会触发 MSBuild 的 **"The command line is too long"**。
因此在树外短路径配置：

```powershell
cmake -S Y:\fpga-lsp-cpp\.agents\worktrees\release -B Y:\rel-build-dev -G Ninja `
  -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl -DCMAKE_BUILD_TYPE=Release `
  -DFPGA_LSP_VERIBLE_ENABLED=ON -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF `
  -DFPGA_LSP_VERIBLE_ALLOW_LTO=OFF
cmake --build Y:\rel-build-dev
ctest --test-dir Y:\rel-build-dev -E docs_clang_tidy
```

### 意外好消息

`release` 树里**没有** `corpus_alpha`，但 `ctest` 仍然 71/71 全过，包括
`td.flow` / `td.session` / `td.diagnostics` / `e2e.lsp_smoke` / `e2e.mcp_smoke` /
`e2e.mcp_flow_smoke` / `e2e.mcp_concurrency` / `e2e.mcp_auth`。

原因：这些用例的 ctest 参数（`--project Y:/corpus_alpha`）指向**本机真实的内部工程**，
而不是仓库内语料。也就是说：
- ✅ 公开仓库的测试**不依赖**语料目录；
- ⚠️ 但这些测试**在本机之外无法复现**，公开版应在文档里如实写明"TD/flow 用例需要自备工程"。

## 剩余泄漏面（文字引用，非语料本体）

`release` 树里仍有以下**文字提及**（不是工程源码，但会泄露内部工程名/路径）：

| 类别 | 位置 | 示例 |
| --- | --- | --- |
| 源码注释里的实测样本 | `src/flow/flow_logic.h:181`、`src/td/td_output.h:22`、`src/constraints/adc.cpp:1240`、`src/mcp/bridge.cpp:3661`、`src/server/lsp_server.cpp:1514`、`src/flow/probe.cpp`、`src/analysis/analysis.cpp` 等 | `Path="Y:/corpus/corpus_alpha"`、`Y:\corpus_alpha 真实工程` |
| 文档 | `doc/commands.md:102,117`、`doc/status.md:702,956`、`doc/design/*.md`、`doc/mcp-usage.md`、`doc/history/gate-reports/*.md`、`doc/verible-generator-upgrade.md` | `corpus_alpha`、`CorpusBeta`、`Y:\corpus_alpha` |
| 测试脚本默认值 | `tests/e2e/lsp_smoke.py:8,257`、`tests/e2e/mcp_smoke.py:41`、`tests/e2e/mcp_auth.py`、`tests/e2e/mcp_concurrency.py`、`tests/e2e/compare_hdl_python.py:9`、`tests/compare_constraints.py:60,81` | `gate-corpus/corpus_alpha`（该目录已不存在）、`Y:/corpus_alpha` |
| 机器/账号名 | `cmake/scripts/verible-generators.cmake`、`doc/history/gate-reports/*` 等 | `C:/Users/author`、`author@outlook.com` |
| 内部文档 | `tests/golden/README.md`（corpus_gamma/corpus_delta/corpus_epsilon）、`tests/PYTHON-BUGS.md`、`tools/audit/probe_mcp.py` | 内部工程清单 |

处理方案（**已脚本化**，见 `tools/audit/sanitize_public.py`）：
1. 纯文字替换：内部工程名/信号名/路径 → 中性占位。脚本内置**单射**映射表，
   跑法见下节。
2. **测试默认值**：`tests/e2e/*.py` 的 `--project` 默认值应由调用方显式传入。
3. `tests/golden/README.md`、`tests/PYTHON-BUGS.md`：要么去标识化，要么整体移出 release。

### 去标识化脚本（每次同步后必跑）

```powershell
# 净化（就地改写）
python tools/audit/sanitize_public.py <公开树根>

# 校验（有残留则退出码 1，适合放进 CI / 发布前检查）
python tools/audit/sanitize_public.py <公开树根> --check
```

**为什么必须脚本化**：每次从私有 `main` 同步文件到公开树，被覆盖的文件会
**重新带回**内部名字。历史上手工同步漏过多次。

**三条硬约束**（都是踩过的坑，改脚本时不要破坏）：

| 约束 | 原因 |
| --- | --- |
| 占位符必须是**文件系统安全**的普通标识符 | 占位符会出现在代码/测试的路径模板里。曾用 `<subdir>`，`<` `>` 在 Windows 目录名非法 → `unit_probe` 崩在 `create_directories` |
| 映射必须**单射**（一个原名对应唯一占位） | 曾用 `pwm_reg\d+_i -> bus_d` 多对一，夹具里 8 个不同信号去重成 7 个，断言全红 |
| **字符串字面量**同样要净化 | 注释不会进二进制，但字面量会。2026-12-01 实测：`TOP/bus_alpha[15:0]` 这类示例进了 VSIX 的 exe 与 `extension.js` |

### VSIX 专门的泄露面

发布前除源码树外，还必须扫描**打包产物**本身——exe 里的字符串是 C++ 字面量，
`extension.js` / `readme.md` 里的示例也会原样进包。检查项：

- 解包 VSIX，对 exe 做 ASCII + UTF-16 字符串扫描，查内部工程名/信号名；
- 对 `extension/**` 文本文件跑 `--check`；
- 确认 exe 里没有内嵌真实 RTL（特征：成对出现 `module … endmodule`、`input [`、`wire [`）。
  实测 0.36.6：`endmodule` 仅出现在关键字/模板片段，无 `input [`/`wire [`，
  即**未内嵌任何真实工程源码**。

## 公开前 checklist（顺序不能反）

- [x] `release` 分支建立、语料/审计/夹具/golden 全部不在索引里
- [x] 工作树里未跟踪的残留文件已删
- [x] 树外构建 + `ctest` 71/71
- [x] 剩余文字引用去标识化（`b826150`：109 文件，全树 0 命中）
- [ ] **合成语料**替换 `corpus_alpha`（保留测试所需的陷阱形状；详见 `tests/gate-corpus/README.md` 的说明）—— 现存缺口只剩 `tests/fixtures/reports/`（7 个 reports_* 用例）
- [x] 根 `LICENSE`（AGPL-3.0-or-later）+ `THIRD-PARTY-NOTICES.md`，并打进 VSIX（`e3d09bf` / `f925201`，实测 vsix 内含 `extension/LICENSE.txt` 与 `extension/THIRD-PARTY-NOTICES.md`）
- [x] 修 `thirdparty/verible/PATCHES.md` 的"0 条"不实陈述（改为 34 处 / 17 文件表，`f925201`）
- [x] 裁掉 `thirdparty/{simdutf/benchmarks,json/tests,json/docs,asio,jcxxgen}`（`2f52caf` / `62d73d2`，3,292 文件；dev+release ctest 均 71/71）
- [ ] `src/` 加 SPDX 头（可选）
- [x] `td_commands.inc`：公开版只保留命令名 + options + 由参数名重建的摘要（`32c4183`），丢弃厂商帮助文本措辞
- [ ] 只有在以上都完成后，才 `git push` 一个**干净的公开仓库**（不是把 `main` 设为 public）

## 日常操作

```powershell
# 在 release 上做事
cd Y:\fpga-lsp-cpp\.agents\worktrees\release

# 把 main 的代码改动拿过来（**不要** merge 整个 main，会把语料带回来）
git checkout release
git checkout main -- src tests/unit tests/e2e vscode-extension/extension.js ...
# 或者用 cherry-pick 单个提交

# 发布 VSIX（在 release 树里构建后）
cd vscode-extension; node scripts/bundle-server.js; npx @vscode/vsce package
```

**永远不要**在 `main` 上执行 `git push origin main:release`，也**不要**
把 `main` 的提交整段 merge 进 `release` —— `git worktree add` 后的第一个提交
（`31c2de0`）就是"删除语料"的那个提交，任何全量 merge 都会把它撤销。
---

## 进度更新（2026-11-26 第二轮）

| 项 | 状态 |
| --- | --- |
| 去标识化 | ✅ 由 `tools/audit/sanitize_public.py --check` 保证全树 0 命中（词表见脚本，不在文档里复述） |
| 占位符可用性修复 | ✅ 去标识化引入的 `%WORKSPACE%`/`%USERPROFILE%` 在 CMake/JS/URI 里不是环境变量，改成 `C:/work/CorpusXxx` 等中性真实路径；`WINFLEXBISON_DIR` 改为 环境变量→LOCALAPPDATA→USERPROFILE 三级回退（否则 CMake 直接 FATAL） |
| 测试跳过而非误报 | ✅ `2a9ebc3`：语料/报告夹具缺失时 `GTEST_SKIP()`（共 78 处守卫） |
| release 树构建 | ✅ 树外 `Y:\rel-build-dev` 构建成功，`fpgalsp-native 0.36.2` |
| release 树测试 | ⚠️ 47/62 通过；15 个失败全部是**数据依赖**（reports_*、report_store、td.flow、e2e.*），不是逻辑回归 |
| `main` 分支 | ✅ 仍 71/71（未受任何影响） |

### 剩余 15 个失败怎么处理（下一步）

1. **`unit.reports_*` + `unit.report_store`（7 个）**：需要 `tests/fixtures/reports/` 的真实 TD 报告。
   → 用合成工程跑一次 TD flow 生成同名夹具（`tests/fixtures/README.md` 有步骤）。
2. **`td.flow` + `e2e.*`（6 个）**：ctest 参数里传了内部工程路径且要求本机 TD。
   → 公开版应改成"未设置 `FPGA_LSP_TEST_PROJECT` 就跳过"（目前脚本层已支持，但 ctest
   传参仍是硬编码）。需要改 `tests/CMakeLists.txt` 的 register 方式。
3. **`parity.reports` / `parity.constraints`**：同上，属于"与旧实现对比"，公开版可以整体跳过。

### 已知仍未处理（需要决策）

- `td_commands.inc` 的 864 条厂商命令 usage 文本（许可风险，见风险评估 H5）。
- `thirdparty/{simdutf/benchmarks, json/tests, json/docs, asio, jcxxgen}` 尚未裁剪。
- 根 `LICENSE` / `THIRD-PARTY-NOTICES.md` / `verible PATCHES.md` 更正 尚未做。
- `README.md` 已去掉"内部 Python 参考实现"叙事；但其它文档里仍有“参考实现”字样（已中性化路径）。

---

## 进度更新（2026-11-26 第三轮）

| 项 | 状态 |
| --- | --- |
| 语言服务器缺失时优雅停用 | ✅ `e3d09bf`（0.36.3）：不再抛 `TypeError: path argument must be of type string`，改为提示 `fpgaLsp.serverPath` / 构建命令；新增回归用例并做负向验证 |
| 许可文件三件套 | ✅ 根 `LICENSE`（AGPL-3.0）+ `THIRD-PARTY-NOTICES.md` + `package.json license` + `.vscodeignore` 白名单 + `bundle-server.js` 打包；实测 vsix 内含两份文件 |
| Verible 改动披露 | ✅ `PATCHES.md`："0 条" → **34 处 / 17 文件**（Apache-2.0 §4(b)） |
| e2e / TD 用例的 Not Run 语义 | ✅ `67cc38d`：未设置 `FPGA_LSP_TEST_PROJECT` 时用 CMake DISABLED 标记（9 项） |
| release 分支插件测试 | ✅ **69/69**（本分支无 build/，测试里给 activate 一个占位 exe） |
| release 分支 ctest（树外构建） | ⚠️ 43 通过 / **10 失败** / 9 Not Run —— 失败**全部**是 `unit.reports_*` + `unit.report_store`（缺真实 TD 报告夹具） |
| main 分支 | ✅ 插件 69/69、ctest 71/71、vsix 0.36.3 已打包安装 |

### 现在唯一剩下的功能缺口

`tests/fixtures/reports/` 的 18 个真实 TD 报告夹具被删后，7 个 reports 解析用例无法运行。
两条路：

1. **合成夹具**：用任一自备工程跑一次 TD flow，把 `gate.qor` / `gate_timing.rpt` /
   `*_phy.area` / `flow.status` 按测试期望的文件名放进 `tests/fixtures/reports/`
   （该目录在 release 分支被 .gitignore 排除，本地可跑、不进仓库）。
2. **让测试吃"结构相同、数值不同"的合成报告**：需要改 `unit.reports_*` 的断言（把硬编码
   数值换成结构断言），工作量较大。

**已完成（2026-11-26 第四轮，`d513d2b`）**：采用方案 2 的变体 —— 用**完全合成**的 TD 报告重建 `tests/fixtures/reports/`（表格语法与真实报告一致、数值全部编造、无任何真实工程名/工号/内部路径），并顺手让 `parity.*` 在缺参考实现时 Not Run。release 树现在 **51/51 通过 + 12 项 Not Run + 0 失败**（树外构建 `Y:\rel-build-dev`）。
