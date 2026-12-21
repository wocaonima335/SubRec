# SubRec OBS P6 · PC3 真机 2 个脚本 bug 修复复审报告（只读）

- 复审范围：`c33457db802895b91c4e181499accc4f8eb0b8f1..9d01ba207ce7bd2fd92bc48bb1f42a9c0c558a90`（1 个 commit `9d01ba2`，2 个文件，+763/−28）
- 行号约定：`ps1:N` 指 `review_obs_p6_pc3fix/files/tools/run_obs_shortfall_matrix.ps1`（= 9d01ba2），`test:N` 指同目录 `test_run_obs_shortfall_matrix.ps1`；`old:N` 指 c33457d 版 `run_obs_shortfall_matrix.ps1`（SHA256 `15d89cb3…d8ed92`，与 PC3 部署版一致）
- 方式：只读。仓库 `SubRec_t24obs` 只用了 `git log/diff/show/branch/rev-parse`。所有探针都在 `review_obs_p6_pc3fix_scratch/` 的副本里运行，用的是本机已有的 pwsh 7.4.6（Linux），**不是 Windows PowerShell 5.1**，也没有真实注册表和计划任务。没有碰 PC3，没有用子代理，没有联网。

## 0. 总体结论：**Pass**

- **Bug 1（工作组账户 0x80070534）已闭环**：任务主体候选按 `WindowsIdentity.Name` → `COMPUTERNAME\USERNAME`（USERDOMAIN 为空或 WORKGROUP 时）或 `USERDOMAIN\USERNAME` → `USERNAME` 的顺序构造，并且不区分大小写去重。只有识别为账户映射失败时才回退到下一个候选；其他错误立即重新抛出。PC3 上第 1 个候选就是 smoke1b 已经验证可用的 `LAPTOP-<REDACTED>\<PC3_USER>`，第 2 个候选也是同一个账户，两层都覆盖了根因。
- **Bug 2（注册表被清空、恢复不完整）已闭环**：全脚本中唯一的注册表建键点（ps1:231）已经去掉 `-Force`，而且只在 `Test-Path` 判定键不存在时才执行。恢复改为“先解析备份 → 删除整棵 `HKCU\Software\SubRec` → `reg import` → 重新导出并逐项比对”。PC3 的 `.reg` 证据用产品解析函数实测：before 与 after-stop 恰好差 `asr\modelDir` 和 `asr\showFloatingLine` 两项（被判为不一致），before 与 after-restore 判为一致。
- **备份保留红线成立**：只有当恢复 0 报错、校验 0 差异，并且任务和进程清理也 0 报错时，才会删除备份。RestoreOnly 和 finally 两条路径都在 pwsh 里做了端到端探针（§4.3 R1–R5）：恢复失败时备份全部保留，并且以非 0 退出。
- **改动边界合规**：只改动了两个 `.ps1` 文件，C++、冻结头、CMakeLists 都是 0 改动。PC3 各条红线没有回退。新增的回归单测在 pwsh 7.4 下 PASS，临时目录清理干净。
- 没有发现 P1/P2。有 7 条 P3：其中 3 条是边缘场景的健壮性问题，2 条是单测覆盖问题（其中“备份保留红线”和“INI 不一致”这两条变异体能通过测试），1 条是单测的防御纵深，1 条是需要真机确认的 `reg import` stderr 风险。

| 类别 | 数量 | 编号 | 说明 |
|---|---|---|---|
| P1 | 0 | — | — |
| P2 | **0** | — | — |
| P3 | 7 | P3-1 … P3-7 | 详见 §7；都不影响 PC3 下一轮冒烟的安全性 |
| 范围外观察 | 1 | O-1 | smoke1b 中 G1/G2 以退出码 2 结束，不属于这 2 个 bug，见 §8 |

---
## 1. 改动边界核验

| 检查 | 命令（`SubRec_t24obs` 只读） | 结果 |
|---|---|---|
| commit / 文件 | `git log --oneline c33457d..9d01ba2`；`git diff --name-status` | 1 个 commit；`M tools/run_obs_shortfall_matrix.ps1`、`A tools/test_run_obs_shortfall_matrix.ps1`，与 `name_status.txt` 一致 |
| C++ / 头文件 / CMake | `git diff --name-only … -- '*.cpp' '*.h' '*.hpp' '*.c' '*.cc' 'CMakeLists.txt' '**/CMakeLists.txt' '*.cmake' \| wc -l` | **0**（含冻结头） |
| Python / 删除 | `-- '*.py'`；`--diff-filter=D` | 0 / 0 |
| 快照一致性 | `git diff c33457d 9d01ba2 \| diff -q - pc3fix.diff`；`git show 9d01ba2:<f> \| cmp - files/<f>` | 都逐字节一致 |
| 规模 | `git diff --numstat` | 409/28（主脚本）、354/0（单测） |
| 编码 | `grep -P '[^\x00-\x7F]'`、CR 计数 | 两个文件都是纯 ASCII、LF 换行，不依赖 BOM，PS 5.1 读取安全 |
| HEAD / 分支 | `git rev-parse HEAD`；`git branch --show-current` | `9d01ba2…` / `ai-subtitle-obs` |

---
## 2. Bug 1：工作组账户映射 0x80070534

| 核查点 | 实现（ps1 行号） | 结论 |
|---|---|---|
| 候选顺序 | :879-916：① `WindowsIdentity.GetCurrent().Name`（:868-877，异常时返回 `$null`，外层 :882-886 再兜一层 try）；② USERDOMAIN 为空或等于 `WORKGROUP`（`OrdinalIgnoreCase`）时用 `COMPUTERNAME\USERNAME`，否则用 `USERDOMAIN\USERNAME`；③ 裸 `USERNAME` | ✓ 顺序合理。①对 SSH 会话最可靠（PC3 上就是 `LAPTOP-<REDACTED>\<PC3_USER>`）；③对应 t24 `reg-task.ps1` 在 PC3 上成功过的写法 |
| 去重与空值 | :905-914：跳过 `IsNullOrWhiteSpace`，按 `ToUpperInvariant` 不区分大小写去重，保持首次出现的顺序；USERNAME 为空时不生成 ②③；COMPUTERNAME 为空时跳过 ② | ✓ 单测 test:101-117 覆盖了 CORP 域、WORKGROUP、小写 workgroup、空域、identity 抛异常、大小写去重 |
| 域账户 / 本地工作组账户 | 域：identity `CORP\alice` 与 ② 重复，去重后为 `[CORP\alice, alice]`。工作组：`[LAPTOP\u, u]` | ✓ |
| `.\user` 形式 | 没有生成 | 可以接受：`COMPUTERNAME\user` 与之等价，并且 LookupAccountName 支持 |
| 只在映射失败时回退 | :949-959：`catch` 里 `if (-not (Test-AccountMappingFailure $_)) { throw }`；判定条件（:918-932）是 `Exception.HResult == 0x80070534`，或者 `[string]$ErrorRecord` 匹配英文消息或 `80070534` | ✓ 拒绝访问、参数错误等会立即通过 `throw` 原样重抛（单测 test:155-160：只尝试 1 次、`StartCount=0`）。任务已存在的情况由 `-Force` 覆盖，不会报错 |
| 全部失败时报错 | :960-962：列出所有候选和各自的错误消息后抛出；没有调用 `Start-ScheduledTask` | ✓ 单测 test:162-165 |
| PS 5.1 兼容 | `Exception.HResult` 在 .NET 4.5+ 上可公开读取；裸 `throw` 在 catch 中会重抛；`break` 在 try 内能正确跳出 foreach；调用方 `@(Resolve-InteractiveTaskUser)`（:943、:1401）不受单元素展开影响；`"{0}: {1}" -f a, b` 的优先级正确 | ✓ |
| DryRun 可见性 | :1401-1406 打印候选账户；只读取当前身份和环境变量，不注册任务 | ✓ 便于 PC3 跑前预检 |
| 残余 | 映射失败的识别依赖 HResult 或英文消息；回退得到的候选没有做 SID 校验 | **P3-1** |

**根因对照**：PC3 证据 `run_smoke1_attempt1.txt` 显示，old:600 的 `Register-ScheduledTask` 报 `HRESULT 0x80070534 … (10,8):UserId`。old:598 用 `"$env:USERDOMAIN\$env:USERNAME"` 拼出了 `WORKGROUP\<PC3_USER>`。smoke1b 只把 USERDOMAIN 改成 `LAPTOP-<REDACTED>` 就注册成功了，G0 也通过了。新代码的候选 ① 和 ② 都得到 `LAPTOP-<REDACTED>\<PC3_USER>`，不再需要临时改环境变量。

---
## 3. Bug 2：注册表键被重建清空、恢复不完整

### 3.1 根因链（用 PC3 证据复现）

1. old:303 的 `Set-RegistryOverrides` 对**已经存在**的 `HKCU:\…\SubRec\asr` 执行 `New-Item -ItemType Directory -Force`。注册表提供程序遇到 `-Force` 时会删除原键再新建，原有值全部丢失。
2. 主循环先执行 `Set-RegistryOverrides`，再注册任务，所以 smoke1 的 G0 虽然在注册任务时就失败了，`asr` 键也已经被清空。
3. old:391-392 的恢复只按快照处理 3 个值：`mode` 写回 live，`pipeline` 和 `executor` 删除。之后旧代码认为恢复成功，删除了备份。
4. 结果：`asr` 下只剩 `mode`。用产品函数 `Convert-RegistryRegFileToState` 在 pwsh 中解析 PC3 的 UTF-16LE `.reg` 文件：before 有 22 条记录，after-stop 有 20 条，缺少的恰好是 `asr\modeldir=D:\SubRec_test\asr-s0-45820161834\models\sensevoice-small` 和 `asr\showfloatingline=true`。这与 `registry-values-after-stop.txt` 和 smoke1b 的 DIFF_COUNT=2 完全吻合。

### 3.2 全脚本注册表写入点清单（ps1）

| 行 | 操作 | 对已存在键的影响 | 结论 |
|---|---|---|---|
| :231 `New-RegistryKey` | `New-Item -ItemType Directory -Path`（**无 -Force**） | 只由 `Ensure-RegistryKey`（:234-244）在 `Test-Path -PathType Container` 为假时调用；父键缺失时递归补建；`HKCU:\` 本身一定存在 | ✓ 消除了重建。即使出现竞态，也只是“键已存在”报错，属于安全失败 |
| :253 `Set-RegistryValue` | `New-ItemProperty -Force` | 只覆盖同名的那一个值，不影响同一键下的其他值和子键 | ✓ |
| :338 / :341 | 旧快照恢复路径里的 `Remove-ItemProperty` 和删除空键（不带 -Recurse） | 只在旧格式备份（没有 `registryExists`、也没有 `.reg`）时执行 | ✓ |
| :376 `Remove-RegistryTree` | `Remove-Item HKCU:\Software\SubRec -Recurse -Force` | 只在 `Restore-RegistryFromBackup` 中执行：要么先把备份解析成功后再删（:608→:609），要么原树本来就不存在（:614-617） | ✓ 有意设计；备份无法解析时不会先删 |
| :382 `Import-RegistryTree` | `reg.exe import` + `$LASTEXITCODE` | 导入备份的整棵树 | ✓（stderr 风险见 P3-4） |
| 其余 `New-Item … -Force`（:220、:744、:1145、:1280、:1282、:1364、:1491、:1530） | 都是文件系统目录（INI 父目录、产物、运行目录、OutputRoot） | 对已存在的目录是幂等的 | ✓ 与注册表无关 |

### 3.3 恢复流程分支（ps1:593-625）

| 分支 | 行为 | 结论 |
|---|---|---|
| registry/both，原树存在 | Create（:573-576）记录 `RegistryHadTree=true` 并导出整棵树；恢复时 :607-612 按“解析 → 删除 → 导入 → 校验”执行 | ✓ 运行期间新增的值和键（如 `pipeline`、`executor`，以及 app 写入的 ui/*）都会被清除，原有的值和键会完整回来 |
| registry/both，原树不存在 | `registryExists=false`、不导出；恢复时 :614-617 删除整棵树，并校验导出结果为空 | ✓（但残留 `.reg` 文件会优先导入，见 **P3-2**） |
| `registryExists=true` 但 `.reg` 缺失 | :619-621 抛出 "Registry backup file is missing"，备份保留 | ✓ 安全失败 |
| 仅 ini 后端 | `registryManaged=false`，:603 直接返回，不碰注册表 | ✓ 修复了上轮 Q4-4 中“纯 INI 运行会导入残留 .reg”的问题 |
| 旧格式备份（c33457d 写的 JSON） | 有 `.reg` 文件时走完整导入并校验；没有时退回快照恢复，此时不做校验 | ✓ 兼容。旧格式在 PC3 上已经没有残留 |

---
## 4. 一致性校验与备份保留

### 4.1 `.reg` 解析与比对（ps1:386-537）

先把 `.reg` 解析成规范化记录：`K|<小写键路径>` 和 `V|{"key","name"(小写),"kind","data"}`，排序后逐条用 `-cne` 比对。下表的“实测”一栏，是在 pwsh 7.4 中直接点源产品函数，然后对 PC3 证据和自造的 UTF-16LE 夹具（`probe_parser.ps1`）运行的结果；同时用 Python 等价移植（`regparse_port.py`/`run_checks.py`）做了交叉验证，两边结果一致。

| 维度 | 实现 | 实测 | 结论 |
|---|---|---|---|
| UTF-16LE BOM | `StreamReader(path, UTF8, detectBOM=true)`（:388） | PC3 四个 `.reg`（FF FE 开头）解析正确，记录数 22/20/22/20 | ✓ |
| 中文 / 非 ASCII | UTF-16 原样保留 | `output\dir = C:/Users/<PC3_USER>/Videos`、夹具里的 `中文目录` 都正确 | ✓ |
| 反斜杠与引号转义 | :396-416 只反转义 `\\` 和 `\"` | `"a \"b\" c"`、`D:\\…\\`、以 `\\"` 结尾的串都正确 | ✓ |
| 多行续行 `\` | :437-450 拼接时去掉续行前导空白 | hex 折行与不折行判为相等（X2） | ✓ |
| 空键 | 产生 `K|` 记录 | 删除空键后判为不等（X4） | ✓ |
| 默认值 `@=` | name="" | 删除默认值后判为不等（X6） | ✓ |
| REG_SZ / DWORD / QWORD(hex(b)) / EXPAND_SZ(hex(2)) / MULTI_SZ(hex(7)) / BINARY(hex:) / NONE(hex(0)) | :478-497 | 都能解析；类型变化（如 dword 变成 "42"）判为不等（X5） | ✓ |
| 键名、值名不区分大小写，数据区分大小写 | 键名和值名 `ToLowerInvariant`；数据用 `-cne` | 改键名大小写后判为相等；`live` 改成 `Live` 判为不等（X3） | ✓ 与注册表语义一致 |
| 值的顺序 | 排序后再比对 | 值重排后判为相等 | ✓ |
| 无法识别的行 | 直接 throw | REG_SZ 中如果出现裸换行会抛出（X7）→ 恢复报错并保留备份 | ✓ 安全方向（Qt 写入的设置中没有多行串） |
| 期望值的来源 | 在删除树**之前**就解析备份（:608） | — | ✓ 备份损坏时不会先删树 |
| PS 5.1 写法 | `[ordered]` + `ConvertTo-Json -Compress`、`[Convert]::ToByte/ToUInt32`、`@()` 包装、`[object[]]` 参数 | 期望值和实际值走同一个函数，序列化差异会互相抵消 | ✓ |

### 4.2 INI 逐字节比对（ps1:627-664）

| 场景 | 行为 | 结论 |
|---|---|---|
| 原文件存在 | `File.Copy(bak → ini, overwrite)` 后，再用 `ReadAllBytes` 先比长度、再逐字节比对（:627-639） | ✓ 没有使用 PS 5.1 中已弃用的 `-Encoding Byte` |
| 原文件不存在 | 删除 ini，然后校验文件不存在（:654-655、:662-663） | ✓ |
| 空文件 | 两边长度都为 0，判为相等 | ✓ |
| 大文件 | PowerShell 逐字节循环较慢；INI 只有几 KB，可以接受 | ✓ |
| 只读 INI | `File.Copy` 抛出 UnauthorizedAccess → 记为错误并保留备份（端到端 R2/R3 实测） | ✓ 安全方向 |
| `.bak` 缺失 | 抛出 "INI backup file is missing"，备份保留（R5 实测） | ✓ |

### 4.3 备份保留红线

| 路径 | 删除备份的前提 | 端到端实测（`e2e_ini.sh`：INI 后端 + T6，不启动进程，不碰注册表） | 结论 |
|---|---|---|---|
| finally（ps1:1581-1619） | `$RestoreErrors.Count -eq 0`。错误来源包括：Stop-ScheduledTask、进程清理、读取备份 JSON、INI 恢复与校验、注册表恢复与校验、Unregister。删除本身失败也计入错误（:1608-1612） | R1：恢复成功 → 备份删除，退出码 0。R2：INI 只读导致恢复失败 → `SubRec.ini.bak` 和 `settings-backup.json` 都保留，:1621 抛出 "backup files were retained"，退出码 1 | ✓ |
| RestoreOnly（ps1:1457-1479） | 同上；删除失败时也会 throw | R3：仍然只读 → 失败并保留，退出码 1。R4：改为可写后 → 恢复、校验、删除，退出码 0 | ✓ |
| 删除顺序 | :677-696 依次删除 `.reg` → `.ini.bak` → marker（marker 最后删）；删除使用 `-ErrorAction Stop` | — | ✓ 但删到一半失败会留下一个指向已删文件的 marker，见 **P3-3** |
| try 抛异常且恢复成功（例如 Bug 1 这类失败） | 恢复已经校验通过，所以删除备份，然后原异常继续向外抛 | — | ✓ 符合红线。PC3 上次抱怨的“失败后备份被删”，根因是旧恢复不完整且没有校验，现在已经消除 |
| try 抛异常且恢复失败 | 备份保留，finally 打印红字错误，然后原异常向外抛 | — | ✓ 但不会输出 “retained under …” 提示，见 **P3-3** |

---
## 5. PC3 红线与回归单测

### 5.1 PC3 红线

| 红线 | 结论 | 依据 |
|---|---|---|
| 严禁通过 SSH 直接启动 appSubRec | ✓ 满足 | 本次只改了账户解析，appSubRec 仍然只由 Interactive 计划任务的 wrapper 通过 `Process.Start` 拉起（ps1:845）。全文件 grep `Start-Process`、`& $SubRecPath`、`Invoke-Expression`，0 命中 |
| 先备份后修改 | ✓ 满足，并且更强 | 备份在第一次调用 `Set-*Overrides`（:1526）之前完成：内存快照、`.reg` 整树导出、INI `.bak`、marker（:1502-1511）。新增 `registryExists`，恢复后必须校验。发现残留 marker 时拒绝启动（:1493） |
| 不截屏 | ✓ 满足 | grep `CopyFromScreen/screenshot/PrintWindow`，0 命中 |
| 拒绝 `SubRec-NewUI-f24864d` 路径 | ✓ 没有回退 | 本次没有新增外部路径输入。`.reg` 临时文件来自 `GetTempFileName`，备份路径派生自已经校验过的 OutputRoot。上轮遗留的 Q3-10、Q4-4（子串匹配、JSON 路径不再复检）维持原状，不新增问题 |
| 不探测真实环境 | ✓ 满足 | 新增的只是读取当前进程身份和环境变量（DryRun 打印候选）；临时导出只针对 `HKCU\Software\SubRec`。单测全部使用 mock，不访问真实注册表和计划任务（但存在防御纵深不足，见 P3-7） |

### 5.2 test_run_obs_shortfall_matrix.ps1 逐段审查

| 段落 | 内容 | 有效性 | 结论 |
|---|---|---|---|
| test:1-57 | 断言工具 | 正确 | ✓ |
| test:59-68 | 用 AST 只点源产品文件中的函数定义，不执行顶层 param 和主流程 | 不会误跑矩阵 | ✓ PS 5.1 支持 `Parser::ParseFile` 和 `FindAll` |
| test:70-90 | 设置脚本级变量；mock 掉 identity 和 `Join-RegistryProviderPath`；保存 4 个环境变量 | 根路径仍然是**真实**的 `HKCU:\Software\SubRec` | △ 见 P3-7 |
| test:97-117 | 候选账户 6 组 | 有效（变异 E“去掉 WORKGROUP 映射”被检出） | ✓ |
| test:119-165 | mock 计划任务 cmdlet；三种情况：映射失败后回退、其他错误不重试、全部映射失败 | 有效（变异 D“任意错误都重试”被检出）。mock 抛出的是字符串异常，覆盖不到真实 CimException 的形态 | ✓ / △ P3-1 |
| test:167-201 | 内存注册表：已有键不重建、其他值保留、缺失键会创建 | 有效（变异 C“无条件 New-RegistryKey”被检出） | ✓ |
| test:203-294 | 完整恢复成功；删除和导入各调用一次；INI 逐字节一致 | 有效（变异 B“跳过校验”、G“不删树”被检出）。但 :249 用单引号写 `` `n ``，换行并没有生效；:292 的断言实际是空转 | △ P3-6 |
| test:296-319 | 校验不一致、导入抛异常、重试 | 能检出“恢复报错”。但 :307、:313 的“保留全部备份”断言是空转：`Restore-SettingsBackups` 本身从不删除备份 | △ P3-6 |
| test:321-338 | 原树不存在时恢复为“不存在” | 有效 | ✓ |
| test:341-353 | finally：还原环境变量，删除 TestRoot | 实测运行后 `tmp/` 下没有 `obs-p6-test-*` 残留；`GetTempFileName` 产生的文件在产品函数的 finally 中删除；没有创建任何注册表键 | ✓ |

**pwsh 7.4（Linux）实测**：原样运行，输出 `PASS: run_obs_shortfall_matrix offline tests`，rc=0，无残留。
**变异测试**（`mutate.py`，每个变异体都用原单测运行）：

| 变异 | 结果 |
|---|---|
| A：finally 和 RestoreOnly 无条件删除备份 | **存活**（红线的判定逻辑没有被测试守护） |
| B：导入后跳过注册表校验 | 检出 |
| C：已有键也重建 | 检出 |
| D：任意错误都回退到下一个账户 | 检出 |
| E：WORKGROUP 不映射到 COMPUTERNAME | 检出 |
| F：跳过 INI 逐字节校验 | **存活** |
| G：导入前不删除整棵树 | 检出 |

**PS 5.1 兼容性（静态审查）**：没有用到 PS 6+ 才有的语法（`??`、三元运算、`-Parallel`、`ForEach-Object -Parallel` 等）；`Set-Item Env:`、`[Environment]::GetEnvironmentVariable` 和 here-string 都可以在 5.1 使用。在 Windows 上，脚本作用域中的同名函数优先于 ScheduledTasks 模块中的 CDXML 函数，mock 能生效。本机没有 Windows PowerShell 5.1，**没有实际在 5.1 上运行**。

---
## 6. PC3 现场证据与根因覆盖对照

| 证据 | 观察 | 新代码覆盖 | 结论 |
|---|---|---|---|
| `run_smoke1_attempt1.txt` | old:600 `Register-ScheduledTask`，`HRESULT 0x80070534`，`(10,8):UserId` | 候选 ① 和 ② 都是 `LAPTOP-<REDACTED>\<PC3_USER>`；英文消息和 `0x80070534` 都能触发回退判定 | ✓ 已覆盖 |
| smoke1b 方案 1（临时把 USERDOMAIN 改为本机名后成功） | 主体使用本机名限定后可以注册，G0 PASS | 与候选 ① 和 ② 等价，不再需要绕过办法 | ✓ |
| `HKCU-SubRec-before/after-stop/after-failed-run.reg` | 只少了 `asr\modelDir` 和 `asr\showFloatingLine`，ui/output 下的值都没有变 | 只有被 override 的 `asr` 段受到 `New-Item -Force` 的影响，ps1:231-244 已经消除；新的校验能把 after-stop 状态判为不一致（实测 P3=False） | ✓ |
| `registry-values-after-restore.txt`、`HKCU-SubRec-after-restore.reg` | 独立备份 `reg import` 后与 before 一致 | 新恢复流程与此等价（删除树、导入、校验），实测 before 与 after-restore 判为相等 | ✓ |
| smoke1 / smoke1b 中“脚本删除了自己的备份，无法 -RestoreOnly” | 旧逻辑在快照恢复“成功”后无条件删除 | 现在必须恢复和校验都 0 差异才删除（§4.3） | ✓ |
| `G0-run01-run-wrapper.ps1` | wrapper 内容与本次修复无关，未变化 | — | — |

**PC3 下一轮冒烟建议的验收口径**：不设置 USERDOMAIN 也能注册任务；脚本自己的 finally 结束后，与独立备份比对 DIFF_COUNT=0，而且不再需要独立备份兜底；`settings-backup.json` 和 `SubRec-backup.reg` 只有在 DIFF=0 时才被删除。G1/G2 的退出码 2 不属于本次修复的验收项（见 O-1）。

---
## 7. 问题清单（P1 0 / P2 0 / P3 7）

### P3-1　映射失败的识别依赖 HResult 或英文消息；回退候选没有做 SID 校验
- **位置**：`tools/run_obs_shortfall_matrix.ps1:918-932`（`Test-AccountMappingFailure`）、`:949-959`
- **场景和原因**：真实的 `Register-ScheduledTask` 抛出的是 CimException。PC3 证据中能确定的信息只有两条：`FullyQualifiedErrorId = "HRESULT 0x80070534,Register-ScheduledTask"`，以及英文消息。`CimException.HResult` 是否等于 0x80070534，离线无法确认（CIM 层把 Win32 码放在 `ErrorData.error_Code` 中）。在中文等本地化系统上，消息会变成“帐户名与安全标识间无任何映射完成。”。探针 H3 显示，只有本地化消息时判定结果为 False，第一个候选失败后就直接抛出，不会回退。另外，回退成功的候选（尤其是裸 `USERNAME`）如果解析到的不是当前控制台用户，任务能注册但不会在当前会话中运行，脚本要等满 `WaitTimeoutSec`（默认 7200 s）才会结束。PC3 是英文系统，并且第一个候选就是正确账户，所以不受影响。
- **修复建议**：在判定中增加 `$ErrorRecord.FullyQualifiedErrorId -match '0x80070534'`，并读取 `$exception.ErrorData.CimInstanceProperties['error_Code'].Value`（等于 1332 或 0x80070534 都算）。注册前先用 `(New-Object Security.Principal.NTAccount $c).Translate([Security.Principal.SecurityIdentifier])` 把候选翻译成 SID，只保留与 `WindowsIdentity.GetCurrent().User` 相同的候选（翻译失败等同于映射失败）。单测补一个“本地化消息 + FQEID”的用例。

### P3-2　残留 `.reg` 文件优先于 `registryExists=false`，导致把陈旧的树导入（上轮 Q4-4 的残余）
- **位置**：`ps1:607-618`（先检查文件是否存在，后检查 `registryExists=false`）；`:551`（无条件写入 `registryBackupPath`）；`:573-576`（树不存在时不清理同名的残留文件）
- **场景**：OutputRoot 中留有 `SubRec-backup.reg`，但没有 marker。例如上一次 Create 已经导出了 `.reg`，随后复制 INI 或写 marker 时失败，而 finally 中的 `Remove-SettingsBackups(null)` 只删除 marker。本次运行开始时 `HKCU\Software\SubRec` 不存在，于是 `registryExists=false`。恢复时会导入这份陈旧的树，又因为校验的期望值也取自这份陈旧文件，校验通过、报 0 错误、删除备份：原本不存在的树被凭空创建了。`probe_stale.ps1` 复现结果：`errors=0 imports=1 treeExistsAfter=True`，内容为 `"mode"="stale"`。PC3 上这棵树一直存在，`export /y` 会覆盖残留文件，所以在 PC3 上不可达。
- **修复建议**：`Restore-RegistryFromBackup` 中先判断 `$hasRegistryExists -and -not $registryExists`，成立时删除树并校验为空，忽略文件。`Create-SettingsBackups` 在树不存在而目标 `.reg` 已存在时拒绝启动或删除该文件。也可以只在确实导出过时才写入 `registryBackupPath`（或者增加 `registryExported` 字段）。

### P3-3　删除备份中途失败会留下指向已删文件的 marker；try 抛异常且恢复失败时缺少“备份已保留”的提示
- **位置**：`ps1:677-696`、`:1466-1478`、`:1493`、`:1607-1621`
- **场景**：（a）恢复和校验已经通过，`Remove-SettingsBackups` 删掉 `.reg` 之后，删除 `.ini.bak` 时失败（例如文件被占用）。这时 marker 还在，但 `.reg` 已经没了。之后每次 `-RestoreOnly` 都会报 “Registry backup file is missing”（R5 是同类探针），新的运行也会因为 marker 存在而被拒绝（:1493），只能人工处理。设置其实已经恢复，不违反红线，但运维上会被卡住。（b）try 已经抛出异常（例如任务注册失败），同时恢复也失败时，finally 只打印红字，:1621 的 “backup files were retained under …” 不会输出，操作员只能看到原始异常。
- **修复建议**：校验通过后，先在 marker 中写入 `restoredVerifiedUtc`（或把 marker 改名为 `settings-backup.restored.json`），再删除其他文件；`-RestoreOnly` 遇到这个标记时只做清理。finally 的 else 分支（:1616-1618）追加 `Write-Host "Backups retained under $OutputRoot; run -RestoreOnly" -ForegroundColor Red`。

### P3-4　`reg import` 把成功提示写到 stderr，在 PS 5.1 非控制台宿主下可能被当作错误（需真机确认）
- **位置**：`ps1:380-384`（`& reg.exe import $Source | Out-Null`），以及 :366-372 的 export
- **场景和原因**：`reg.exe import` 会把 “The operation completed successfully.” 写到 stderr。在 PS 5.1 的非控制台宿主（ISE、PSRemoting/Invoke-Command、部分 CI 或代理宿主）中，原生命令的 stderr 会被包装成 NativeCommandError，再加上 `$ErrorActionPreference="Stop"`，导入实际已经成功也会抛出异常。后果是：注册表恢复被判失败，校验被跳过，备份被保留（安全方向）；但每一轮都会以失败结束，`-RestoreOnly` 也一直失败。通过 SSH 运行的 ConsoleHost 通常不会重定向 stderr，所以风险较低。但 c33457d 在 PC3 上只执行过 export，**从来没有执行过脚本内的 import**（旧代码走的是快照分支），这条路径在 PC3 上还没有经过实测。
- **修复建议**：在 Import 和 Export 中局部设置 `$ErrorActionPreference='Continue'`，用 `$out = & reg.exe import $Source 2>&1 | Out-String` 收集输出，只根据 `$LASTEXITCODE` 判定成败，失败时把 `$out` 写进异常消息。也可以改用 `Start-Process reg.exe -ArgumentList … -Wait -PassThru -NoNewWindow -RedirectStandardError <tmp>`。建议先在 CI 的 Windows runner 或开发机上用临时键验证一次，不要在 PC3 上探测。

### P3-5　相对路径下，.NET API 与 PowerShell/reg.exe 的当前目录不一致
- **位置**：`ps1:388`（StreamReader）、`:632-633`（ReadAllBytes）、`:651`（File.Copy），对比 `:369`、`:382`（reg.exe 使用 PowerShell 的当前位置）和各处 `Test-Path`
- **场景**：`-OutputRoot` 或 `-SettingsPath` 传入相对路径，而当前会话执行过 `Set-Location`（PS 5.1 不会同步 `[Environment]::CurrentDirectory`）。这时 `Test-Path` 和 reg.exe 按 `$PWD` 解析，StreamReader 和 File API 却按进程的当前目录解析。结果是 `.reg` 解析时读不到文件或读错文件，恢复报错并保留备份（安全方向，但恢复无法完成）。PC3 使用的是绝对路径 `D:\SubRec_test\…`，不受影响。File.Copy 的问题在旧代码中就存在，本次新增的 StreamReader 和 ReadAllBytes 扩大了影响面。
- **修复建议**：参数校验之后统一转成绝对路径：`$OutputRoot = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputRoot)`，`SettingsPath`、`SubRecPath`、`AppOutputRoot` 同样处理。

### P3-6　回归单测对“备份保留红线”和“INI 不一致”没有守护，部分断言是空转
- **位置**：`tools/test_run_obs_shortfall_matrix.ps1:249`、`:282`、`:292`、`:307`、`:313`；对应产品代码 `ps1:1466-1478`、`:1607-1621`、`:658-664`
- **原因**：
  - 变异 A（finally 和 RestoreOnly 无条件删除备份）和变异 F（跳过 INI 逐字节校验）都能让单测 PASS。删除决策写在脚本顶层，单测只点源了函数，覆盖不到。
  - :307 和 :313 的“保留全部备份”断言，测的是一个本来就不会删除备份的函数，是空转。
  - :249 用单引号写 `` `n ``，替换后的内容里是字面上的反引号加 n。这一行如果真被解析会抛异常（X9），只是 mock 的 Remove/Import 会整段替换内容，所以它从来没有被解析过，:292 的“运行期多出的值和键被清除”也是空转。
  - :282 只检查了调用次数，没有检查“先删后导”的顺序。
  - 夹具没有覆盖 UTF-16LE BOM、中文、`\` 续行（这些本复审已用探针补测，结果通过）。
  - 单测没有接入 CI。
- **修复建议**：
  - 把顶层的“清理决策”抽成函数（例如 `Complete-SettingsRestore -Backup -Errors`），在 RestoreOnly 和 finally 中复用，并在单测中断言：有错误时三个备份文件都保留；删除失败时会报错。
  - 增加 INI 不一致用例：mock `Test-FileBytesEqual` 返回 `$false`，或者让 `.bak` 在复制后被改动，期望报错。
  - :249 改用双引号；把 Import mock 改成“合并”语义，以贴近 `reg import`，并在 mock 中记录调用顺序。
  - 把 PC3 的 `HKCU-SubRec-before-smoke1.reg` 和 `after-stop.reg`（UTF-16LE）作为夹具，断言两者不等，且差异恰好是 modelDir 和 showFloatingLine。
  - 在 Windows CI job 中用 `powershell.exe -File`（5.1）运行这个单测。

### P3-7　单测使用真实的 HKCU 根路径，防御纵深不足
- **位置**：`test:71-73`（`$RegistryTreeRoot`、`$RegistryRoot` 指向真实的 `HKCU:\Software\SubRec…`）；mock 定义在 `test:167-181`、`:203-223`
- **场景**：目前所有注册表原语都已经被 mock（已逐一核对：Test-RegistryKeyExists、New-RegistryKey、Set-RegistryValue、Test-RegistryTreeExists、Export、Remove、Import），所以现在是安全的。但如果以后产品代码重构时绕过这些封装，直接调用 `New-Item -Force` 或 `Remove-Item`（原 bug 正是这样内联写的），开发机或 PC3 在 Windows 上运行这个单测时，就会直接操作真实的 `HKCU\Software\SubRec`。在 Linux 上则只会因为 HKCU 驱动器不存在而“碰巧”失败。
- **修复建议**：把单测中的三个根路径改成沙箱键 `HKCU:\Software\SubRec-ObsP6-SelfTest-<guid>`，在 finally 中删除这个沙箱键；开头加一道保护：`if ($RegistryTreeRoot -notmatch 'SelfTest') { throw }`。再加一条静态断言：产品文件中不允许出现针对 `$Registry*` 变量的 `New-Item … -Force`。

---
## 8. 范围外观察（不计入 P1/P2/P3）

**O-1　smoke1b 中 G1/G2 以退出码 2 结束，与这 2 个脚本 bug 没有因果关系，需要另行定位。**
- 退出码 2 的门禁在 `capture/autotest_subtitle.h:138-140`，只检查 `hooksEnabled()`、`service->available()` 和 `state()!="off"`。`available` 只取决于 `asr/` 下的 DLL 或 exe 是否存在（`subtitle/service/subtitle_service.cpp:383/385`、`subtitle/runtime/asr_backend.cpp:30`），与 `asr/modelDir` 无关。所以 Bug 2 清空 modelDir **不能**解释这次门禁失败。
- smoke1b 推测的原因是“`QSettings("SubRec","SubRec")` 跟随了 IniFormat”。这与 Qt 的语义不符：这个构造函数固定使用 NativeFormat，`setDefaultFormat` 对它无效。而且 `autotest_shell_settings.h:30-32` 在构造 ShellSettings 之后立即恢复了默认格式。这个推测的可信度存疑。
- 另外，smoke1b 中 G1/G2 运行时，`asr\modelDir` 已经在 G0 设置阶段被 `New-Item -Force` 清空了，因此 smoke1b 中 G1/G2 的证据本身也受到了 Bug 2 的污染。本次修复后重跑时，即使门禁问题还没解决，modelDir 至少会保留。
- 建议单独立项：在门禁的 `qWarning` 中同时输出 `available()`、`state()` 和 `useObs`，在 C++ 侧排查。本复审只做记录，不扩大范围。

---
## 9. 复审方法与未覆盖项

- **已执行**（都在 `review_obs_p6_pc3fix_scratch/` 中）：
  - `run_checks.py` 和 `regparse_port.py`：用 Python 等价移植解析 PC3 的 `.reg` 和边界夹具。
  - `probe_parser.ps1`：在 pwsh 7.4 中直接点源产品函数，验证解析、比对和映射失败判定。
  - `probe_stale.ps1`：复现 P3-2。
  - `mutate.py`：7 个变异体。
  - `e2e_ini.sh`：INI 后端 + T6 的端到端 R1–R5，验证 finally 和 RestoreOnly 的保留红线。
  - 原样运行新单测：PASS。
- **没有覆盖**：
  - Windows PowerShell 5.1 实机运行。
  - 真实注册表上 `New-Item`、`Remove-Item -Recurse` 和 `reg.exe export/import` 的行为（含 P3-4 的 stderr 问题）。
  - 真实 CimException 的 HResult 形态（P3-1）。
  - 以上都只能在 Windows 环境中确认。建议在 CI 的 Windows runner 或开发机上用沙箱键验证，**不要在 PC3 上探测**。
- 签字：**Pass**（P1=0，P2=0，P3=7）。两个 bug 的根因都已经覆盖，PC3 红线没有回退。P3-1、P3-2、P3-4 建议在 PC3 下一轮冒烟前顺手修掉；P3-3、P3-5、P3-6、P3-7 可以在后续合并处理。

核对材料清单：`review_obs_p6_pc3fix/{commits.txt, name_status.txt, revs.txt, pc3fix.diff, files/tools/run_obs_shortfall_matrix.ps1, files/tools/test_run_obs_shortfall_matrix.ps1, pc3_evidence/smoke1_summary.md, pc3_evidence/smoke1b_summary.md, pc3_evidence/smoke1_fail1/(run_smoke1_attempt1.txt, registry-values-before/after-stop/after-restore.txt, HKCU-SubRec-before-smoke1/after-stop/after-failed-run/after-restore.reg, G0-run01-run-wrapper.ps1, obs_smoke1_partial/T1/G0/run01/run-wrapper.ps1)}`；`SubRec-obs-aligned-design.md` §6.1–§6.3；`SubRec-obs-p6-rereview4.md`（以及 rereview/rereview2/rereview3/review 中的 PC3 红线条目）；`SubRec_t24obs` 只读的 `git log/diff/show/branch/rev-parse`（c33457d 与 9d01ba2，含 `old` 版脚本 SHA256 `15d89cb3…d8ed92`，`capture/autotest_subtitle.h`、`subtitle/service/subtitle_service.cpp`、`subtitle/runtime/asr_backend.cpp`、`autotest_shell_settings.h`、`main.cpp` 的相关片段）；`review_obs_p6_pc3fix_scratch/` 中的探针与日志。
