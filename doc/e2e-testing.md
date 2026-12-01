# e2e 与真机测试操作手册

> 面向维护者。**单元测试**怎么跑看 [build.md](build.md) 的「测试」一节；
> 这份文档只讲**需要真实 TD 进程 / 真实 `.al` 工程**的用例：
> `e2e.*`（5 条）与 `td.*`（4 条 + `unit.td_service`）。

## 1. 什么时候用这份文档

| 你想验证 | 用哪个 |
| --- | --- |
| 纯逻辑 / 解析 / 协议形状 | `ctest -L unit`（不需要 TD，见 build.md） |
| **整条 LSP 链路**：initialize → didOpen → 诊断 → shutdown，且断言**0 个残留 `td_commands_prompt.exe`** | `ctest -L e2e` |
| **MCP 服务端**：工具表、鉴权、并发、flow 工具 | `ctest -L e2e` |
| **真跑综合 / 布线 / BitWizard** | `ctest -L td` |
| Python 参考实现的对等性 | `ctest -L parity`（见 §7.6） |

## 2. 前置条件

| 项 | 要求 | 说明 |
| --- | --- | --- |
| TangDynasty | 已安装且 license 可用 | 默认自动探测（`TD_RELEASE*` 目录名）；也可用 `--td <安装根>` 或 `TD_ROOT` / `ANLOGIC_TD_ROOT` / `TD_HOME` / `TD_INSTALL_DIR` 显式指定 |
| `td_commands_prompt.exe` | 随 TD 安装 | e2e 用 **PID 差集**断言退出后无残留（PYTHON-BUGS P-5） |
| Python 3 | 3.10+ | e2e 脚本是 Python；MCP 冒烟也依赖它 |
| 构建产物 | `build/bin/fpgalsp-native.exe` | 见 build.md |
| **可写的 `TEMP`** | ⚠ 见 §7.1 | 受限令牌 / 沙箱环境下必须显式指定 |

## 3. 两种运行环境的差别（重要）

同一份 `tests/e2e/CMakeLists.txt`，在两个分支上的**注册条件不同**：

| | 私有 `main` | 公开 `release` |
| --- | --- | --- |
| `e2e.*` / `td.*` 注册 | **总是注册** | 未设 `FPGA_LSP_TEST_PROJECT` 时用 `DISABLED` 标成 **Not Run** |
| 默认工程来源 | 仓库内语料 `tests/gate-corpus/<语料>/` | 无（不附带任何工程） |
| 自备工程 | `lsp_smoke.py --project <dir>` 可覆盖 | `--project` 或环境变量 `FPGA_LSP_TEST_PROJECT` |

```powershell
# 公开 release 分支启用真机用例
$env:FPGA_LSP_TEST_PROJECT = 'C:/path/to/your/project'
```

> 公开分支上没设这个变量时，`ctest -N` 里这些用例显示 `(Disabled)`、
> 运行时显示 `***Not Run (Disabled)` —— 这是**正确行为**，不是失败。

## 4. 推荐流程：在**隔离副本**上跑，而不是直接对真实工程跑

### 4.1 为什么必须隔离

真机用例会真的启动 TD 并写盘。TD 拿到 `.al` 根节点里的 `Path` 后，会把它当作工程根：

```xml
<Project Version="3" Minor="2" Path="D:/work/my_fpga_project">
```

于是 `*_Runs/`、`log/`、`.fpgalsp/` 会落在 **`Path` 指向的目录**，而不是你复制出来的副本。
**如果 `Path` 还指回原工程，你的真实工程就被写了。**

隔离的关键是**两步**：复制副本 **+ 改写副本 `.al` 的 `Path`**。只复制不改 `Path` 等于没隔离。

### 4.2 准备隔离副本（PowerShell）

```powershell
# 1) 选一个可写、且不在真实工程里的位置
$work = 'D:\work\_e2e'                 # 或 $env:TEMP 下（注意 §7.1）
$src  = 'D:\work\my_fpga_project'      # 你的真实工程（只读它，不写它）
$dst  = Join-Path $work 'proj'

Remove-Item -Recurse -Force $work -ErrorAction SilentlyContinue
New-Item -ItemType Directory $work -Force | Out-Null
Copy-Item $src $dst -Recurse -Force

# 2) 丢掉上一次遗留的 TD 派生目录（被取消过的 run 里有 .stop.f，会干扰下次流程）
foreach ($g in '.fpgalsp', 'log') {
    Remove-Item -Recurse -Force (Join-Path $dst $g) -ErrorAction SilentlyContinue
}
Get-ChildItem $dst -Directory -Filter '*_Runs' |
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue

# 3) ★ 把副本 .al 的 Path 改成副本自己 ★
#    注意：必须锚定到 <Project ...> 上的那个 Path 属性。
#    直接 `-replace 'Path="[^"]*"'` 会连 <File Path="src/top.v"> 一起改掉，
#    把所有源文件条目毁了 —— 这是个真实踩过的坑。
$al = Get-ChildItem $dst -Filter '*.al' | Select-Object -First 1
$text = [System.IO.File]::ReadAllText($al.FullName)
$dest = $dst -replace '\\', '/'
$text = $text -replace '(<Project[^>]*\sPath=")[^"]*(")', ('$1' + $dest + '$2')
[System.IO.File]::WriteAllText($al.FullName, $text)

# 4) 核对：Path 必须指向 $dst
Select-String -Path $al.FullName -Pattern 'Path=' | Select-Object -First 1
```

### 4.3 跑

```powershell
# 受限令牌 / 沙箱环境下必须有（见 §7.1）
$env:TEMP = 'Y:\_tmp_test'; $env:TMP = 'Y:\_tmp_test'
New-Item -ItemType Directory $env:TEMP -Force | Out-Null

cd Y:\fpga-lsp-cpp
ctest --preset windows-msvc-release -L e2e --output-on-failure
ctest --preset windows-msvc-release -L td  --output-on-failure
```

想指定工程时（`ctest` 不接受自定义参数，所以单脚本直跑）：

```powershell
python tests/e2e/lsp_smoke.py --server build\bin\fpgalsp-native.exe --project Y:\_e2e\proj --timeout 300
```

### 4.4 跑完确认原工程没被写

```powershell
# 原工程的最近修改时间应该早于你开始跑的时间
Get-ChildItem $src -Recurse -File | Sort-Object LastWriteTime -Descending |
    Select-Object -First 3 FullName, LastWriteTime
```

`lsp_smoke.py` 内部也自带这条断言（`declared_projects_touched()`）：
它从 `.al` 里读出**声明的真实工程根**，断言本次运行期间那里零写入。

## 5. 各用例验什么

### `e2e.*`（`ctest -L e2e`）

| 用例 | 验什么 | 实测耗时（2026-12-01） |
| --- | --- | --- |
| `e2e.lsp_smoke` | initialize 能力声明与 `doc/protocol.md` 逐项一致；`didOpen` 真实 `.v`；`fpgalsp.info` 的 family/device/top/HDLs；`fpgalsp.check` 触发真实 TD 检查并全量发布诊断（**不截断**：TD 诊断数 == 报告数）；`fpgaLsp/moduleTree`；`shutdown`/`exit` 干净退出 + **0 残留 TD 进程** | 5.6 s |
| `e2e.mcp_smoke` | 28 项：版本协商、工具可见性（默认 38 / `--allow-flow` 46 / `--allow-write` 50）、未知工具返回 `isError` 而不是 `-32601`、禁用工具的提示 | 0.8 s |
| `e2e.mcp_flow_smoke` | flow 工具链：`fpga_flow_status` → `run` → `cancel` → `wait` → `log` → `issues`；**在副本上跑**，断言原语料无新增 `*_Runs` / `.fpgalsp` | 0.9 s |
| `e2e.mcp_concurrency` | 多客户端并发：用「半行不换行」卡住第一个连接，断言第二个仍能 ping 通；`FPGALSP_MCP_CLIENTS=1` 时超限连接收到 `-32002` | 1.3 s |
| `e2e.mcp_auth` | 端点文件 `mcp-endpoint-<port>.json`（真实端口 / 32 位十六进制 token / pid）；`FPGALSP_MCP_REQUIRE_TOKEN=1` 下无 token 被 `-32001` 拒绝；attach 代理会替旧客户端注入 token | 0.9 s |

合计约 **9.5 s**。

### `td.*`（`ctest -L td`）

| 用例 | 验什么 | 实测耗时 |
| --- | --- | --- |
| `td.flow` | 真跑一次综合到完成；断言产物、`flowStatus` 字段、取消后 0 残留 | 10.4 s |
| `td.diagnostics` | TD 诊断全链路 | 6.2 s |
| `td.session` | 会话层：超时必杀、`Kill` 后无残进程、连续命令 | 5.4 s |
| `td.bench` | 分段计时基准（真机，默认不在无 `-L` 的 ctest 里跑） | 18.2 s |
| `unit.td_service` | TD 服务单飞 / 去抖（纯单元，但带 `td` 标签） | 0.6 s |

合计约 **41 s**。这些用例都带 `RUN_SERIAL TRUE` + `RESOURCE_LOCK "td-process"`：
同一时刻只允许一个 TD 会话，避免进程计数与资源争用互相干扰。

## 6. 全量基线（2026-12-01，本机）

```
ctest --preset windows-msvc-release -E docs_clang_tidy   ->  71/71 通过
  e2e 5/5 通过（9.5 s）   td 5/5 通过（41 s）   parity 2/2 通过（1.3 s）
```

## 7. 常见失败判读

### 7.1 `%TEMP%` 不可写 → 子进程什么都写不进去（**最容易踩**）

**现象**：`mcp_auth` 报 `FAIL: 端点文件 ... 没有出现`；或 `--log` 指定的文件不存在；
或 ctest 里某些用例莫名失败，但手工跑同一命令又是好的。

**根因**：受限令牌 / 沙箱（企业安全策略、CI、DSH 这类受控环境）下：

| 目录来源 | 你（父进程）能写 | 我们启动的 native 子进程能写 |
| --- | --- | --- |
| `tempfile.mkdtemp()` | ✅ | ❌ DACL 只有 SYSTEM / Administrators / OWNER RIGHTS，**没有继承来的 Everyone** |
| `os.makedirs()` / `mkdir` | ✅ | ✅ 继承父目录 ACL |

**处置**：
1. 把 `TEMP`/`TMP` 指到一个可写目录（§4.3）；
2. 如果是**新写测试脚本**，用 `tests/e2e/project_isolation.py::make_writable_tempdir()`
   而不是 `tempfile.mkdtemp()`（已有 `mcp_auth` / `mcp_concurrency` / `mcp_flow_smoke` 在用）。

### 7.2 真实工程被写了

**现象**：原工程目录里冒出 `*_Runs/`、`log/` 或文件被改。

**根因**：复制了工程但**没改 `.al` 的 `Path`**（§4.1）。

**处置**：按 §4.2 第 3 步重做；检查 `Path=` 是否指向副本。

### 7.3 `语料目录无新增项` 失败，新增的是 `log`

**现象**：`FAIL 语料目录无意外新增项（新增 ['log'] ...）`。

**说明**：`log/` 是**设计产物** —— 0.28.0 起会话结束时会把 TD 的
`td_*.log` / `minidump-*.dmp` 从 `.al` 目录归位到 `<al>/log/`（模仿 TD GUI，
见 `src/flow/flow_runner.cpp` 的 `options.log_dir`）。
`lsp_smoke.py` 已把 `log` 列入白名单；除它之外的任何新增/消失才算隔离失效。

### 7.4 `files.hdl` 数量对不上

**根因**：断言写死了数量，而语料改过（历史上出现过写死 20、实际 21）。
现在已改为**语义断言**：与 `.al` 里实际声明的 HDL 文件数比较。
如果你看到这条失败，先数一下 `.al`：

```powershell
(Select-String -Path <工程>\*.al -Pattern '<File Path=".*\.(v|sv|vhd|vh|svh)"').Count
```

### 7.5 `***Not Run` / `(Disabled)`

不是失败。见 §3：公开分支没设 `FPGA_LSP_TEST_PROJECT` 时就会这样。
`ctest -N` 能看到 `(Disabled)` 标记。

### 7.6 `parity.*` 报缺参考实现

`parity.reports` / `parity.constraints` 是**和 Python 参考实现逐字段对拍**的门禁：
C++ 侧先导出 JSON，再在 Python 进程里 `import fpgalsp.adc / fpgalsp.sdc / fpgalsp.reports`
对同一份文本重算一遍，逐字段 diff（约束侧共 93 个结构：真实语料 + 35 个边界输入）。

```powershell
$env:FPGA_LSP_PYTHON_ROOT = 'C:/path/to/fpga-lsp'   # 参考实现仓库根（含 fpgalsp/ 包）
ctest -L parity --output-on-failure
```

未设置时回落到脚本里的历史默认值；两者都不存在时，configure 会明确打印
`对等门禁: 跳过注册（未找到 Python 参考实现: <实际查找路径>）—— 设 FPGA_LSP_PYTHON_ROOT 可启用`，
不会静默消失。另需对应语料（`gate-corpus/<语料>/constrains/pin.adc`）。

### 7.7 `***Not Run`（不是 Disabled）—— 多半是构建正在删 exe

**现象**：`ctest` 报 `***Not Run`，看起来像用例失败。

**根因**：**一边构建一边跑 ctest**。构建会删除并重链 `build/bin/*.exe`。

**处置**：构建跑完再跑 ctest（build.md 末尾也记了这条）。

### 7.8 两棵树不要同时跑 `td.*` / `e2e.*`

`RESOURCE_LOCK` 只在**单个 ctest 进程内**生效；`main` 与 `release` 两棵树的
`td.*` 同时跑会互相抢 TD 进程与 `td_commands_prompt.exe` 计数，产生假失败。

### 7.9 `e2e.mcp_concurrency` 偶发红（已知 flaky，非产品缺陷）

**现象**：全量 `ctest` 偶尔 `e2e.mcp_concurrency` 失败，单独重跑就过。
本机统计：单独连跑 10 次全过；全量套件里约 4 次中遇到 1 次。

**根因**：这条用例的断言天然带时序，且端口是"先 `free_port()` 再 bind"，
中间可能被别的进程抢走。用例本身已有多层防御：

* `start_ready_server` 端口被抢 → 换端口重试 **5 次**
* `main` 整个场景重试 **3 次**
* 时序断言的阈值留了余量（`elapsed < 2.0`，实测通常 `0.000s`）

**处置**：
1. 先单独重跑确认：`ctest -R e2e.mcp_concurrency --output-on-failure`；
2. 失败时用例现在会打印**服务端日志尾部**（`--- server log (tail N) ... ---`），
   看是端口抢占、握手超时，还是真的 `-32002` 语义变了；
3. 只有在**单独重跑也稳定失败**时，才当产品回归处理。

> 不要用"把阈值调大"来消灭这个红：`elapsed < 2s` 是这条用例的核心语义
> （旧实现会永久阻塞），放宽到看不出差别就等于删掉了断言。

## 8. 清理

```powershell
Remove-Item -Recurse -Force Y:\_e2e
Get-Process td_commands_prompt -ErrorAction SilentlyContinue   # 应为空
```

如果还有残留 TD 进程：

```powershell
Get-Process td_commands_prompt | Stop-Process -Force
```

（正常情况下 Job Object 会整树终止，测试也会断言 PID 差集为 0；有残留说明 P-5 回归了，
应当当作 bug 处理而不是简单清理。）

## 9. 相关文档

| 文档 | 内容 |
| --- | --- |
| [build.md](build.md) | 构建、preset、`ctest` 全量跑法与并行度 |
| [protocol.md](protocol.md) | e2e 断言所依据的 LSP/MCP 能力声明 |
| [mcp-usage.md](mcp-usage.md) | MCP 工具怎么串（`e2e.mcp_flow_smoke` 覆盖的部分） |
| [../tests/PYTHON-BUGS.md](../tests/PYTHON-BUGS.md) | P-5（残留 TD 进程）等历史缺陷登记，e2e 断言的来源 |
| [../tests/gate-corpus/README.md](../tests/gate-corpus/README.md) | 语料目录说明；公开版为何不含真实工程语料 |