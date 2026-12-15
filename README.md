# IDBS：数据库系统实验工程

面向第一次实现数据库引擎的学生开发者，根据清华大学 [数据库系统概论实验教程](https://thu-db.github.io/dbs-tutorial/) 整理开发手册，并提供 C++17 工程骨架。

当前已实现页式文件管理、单线程缓存池、page_guard、定长记录页、记录文件的初始化与增删改查、记录扫描和行编码。catalog 模块支持 JSON 元数据保存、数据库创建/选择/删除、普通建表、表的查询/打开/关闭/删除及 table_lease 借用管理，并有对应测试。主键、外键的定义转换已实现；索引、约束执行、连接、聚合、排序和批量导入尚未实现，带主键或外键的建表请求暂时报 `feature_unsupported`。CLI 已接入 `statement_reader`、`engine` 和批处理/交互 formatter，可通过单表 MVP 端到端闭环。仓库根目录 `IDBS/` 同时是构建、课程评测和示例命令的工作目录。

## 编译与运行

需要 CMake 3.21+、支持 C++17 的编译器和 Java 11+ 运行环境。CLI 测试另需 Python 3。
ANTLR 4.13.2 的生成工具和 C++ runtime 源码已随仓库保存，配置与构建不下载依赖。
CMake 会从官方 `grammar/SQL.g4` 自动生成 Lexer、Parser 和 Visitor，输出到构建目录的
`generated/sql/`。Java 安装和生成步骤见 [工具说明](tools/README.md)。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build -j2
ctest --test-dir build --output-on-failure --no-tests=error
./build/mydb --help
./build/mydb
```

CTest 包含 `unit_statement_reader`（拆句与输入错误）、`unit_sql_grammar`（ANTLR 文法与 Visitor）、`unit_select_ast`（SELECT AST 与解析错误报告）、`unit_statement_ast`（其余语句 AST 与 reader 衔接）、catalog 单元测试和 `catalog_restart` 集成测试。后者启动三个独立进程，验证跨页记录的插入、更新、删除，以及数据库删除和重建在正常退出后能够持久保存；Linux 下还通过故障注入验证写入、关闭、重命名和文件删除失败的处理。

ANTLR 生成代码作为 `db_parser` 的公开依赖，供 AST 转换成员使用。`parser::parse_one()` 已覆盖当前 `SQL.g4` 的全部语句：数据库命令、建表及约束、INSERT/UPDATE/DELETE/LOAD、所有 ALTER 分支，以及带聚合、分组排序、LIMIT/OFFSET 和嵌套子查询的 SELECT。独立 NULL 和注释转换为无操作节点。词法及语法错误通过 `db_error` 返回一基行列位置，不直接打印。AST 保留名字、数值和字符串原文；名称解析、类型检查与基础 SQL 执行由 `db_execution` 负责。

绑定数据结构位于 `include/db/execution/bound.h`，解析 AST 位于 `include/db/parser/ast.h`。`src/execution/execution.cpp` 已实现字面量转换、完整语法的 visitor 绑定及静态语义检查；绑定只读取目录快照，不打开记录文件。SeqScan、Filter、Projection 已实现，共用 executor 生命周期；Filter 的列映射和子查询由 filter_context 接入规划层提供的列解析器/执行器工厂。mutation_service 已实现基础行插入、更新、删除及执行进度记录，索引维护和主外键检查尚未接入。result_spool 和 rid_spool 已实现有内存预算的暂存、封存、读取和清理；rid_spool 按页号、槽号排序去重，供扫描结束后修改目标记录。两者超预算均报错，尚不支持磁盘溢出；批处理及交互 formatter 已接入 CLI。`unit_execution` 覆盖绑定、查询流水线、基础行修改、结果暂存与错误路径；绑定成功不代表相应存储操作已实现。

`engine` 已提供库接口并接入 `mydb`：数据目录独占锁、初始化及受控重置、库表命令、单表查询（含 LIMIT/OFFSET 和相关子查询）、INSERT/UPDATE/DELETE、失败分类和显式关闭。查询结果独立于引擎持有；UPDATE/DELETE 先收集并封存 RID 再修改。重置和 DROP DATABASE 只清理目录登记的文件，保留无关文件。连接、聚合、排序、索引/主外键维护、LOAD 尚未实现，会明确返回 `feature_unsupported`。`unit_engine` 覆盖重启、进程锁、预算拒绝及写入/清理/关闭故障。

`write_batch` 输出 CSV、固定错误消息和 `@` 结束符；`write_interactive` 输出表格和行数，两者均在输出完成后刷新并检查流状态。FLOAT 固定两位小数，DESC 输出字段及约束声明；查询 spool 在成功结束符之前清理，输出失败不会追加第二个错误块。`unit_formatter` 校验协议、流状态保留、写入/刷新失败，并逐字对照 `examples/mvp.expected`。

规划／优化层已按[计算图方案](docs/DEVELOPMENT_PLAN.zh-CN.md#query-planning)实现：`graph_node` 基类统一描述关系、标量、条件和参数化子查询节点，`node_output` 基类统一描述标量、三值逻辑和行流输出。`src/planner/planner.cpp` 负责图容器、合法性校验（G0）、构图（G1）和静态分析（G2）；`src/planner/optimizer.cpp` 负责基线物理化（G3）、访问路径选择（G4）和五项图优化（G5，均默认关闭待逐项验收）。`unit_planner` 覆盖校验、构图、分析、物理选择与五项优化测试。引擎当前仍通过执行器工厂组装单表执行流水线，图执行与索引扫描待后续步骤接入。

交互输入 `exit` 或读到 EOF 会正常关闭引擎并退出。批处理快速检查可运行：

```bash
./build/mydb -b --data_dir /tmp/idbs-quick --init
printf 'SHOW DATABASES;\n' | ./build/mydb -b --data_dir /tmp/idbs-quick
```

`--init` 会初始化空目录或对已归属的 IDBS 目录执行受控重置并保留无关文件；`--data_dir` 指定数据根目录；`-d` 在启动时选中已有数据库；`-f`/`-t` 导入功能暂未实现，调用时会明确报错退出。

当前使用 VS Code + WSL，在 WSL 终端中执行以下命令打开工程：

```bash
cd /home/zypca/IDBS
code .
```

Windows 端安装微软的 WSL 扩展；打开后左下角应显示 `WSL: ...`。在这个窗口中安装推荐的 C/C++ 和 CMake Tools 扩展，确保它们安装在 WSL 中。按 `Ctrl+Shift+B` 配置并编译 Debug；通过“终端 → 运行任务”选择 `IDBS: 运行` 或 `IDBS: 测试`。

## 开发资料

开发任务书、接口契约、实现指南和审查记录保存在本地 `docs/`，由 `.gitignore` 排除，不随仓库提交；新克隆的仓库不包含这些文档。函数接口说明保留在源码注释中。

[示例与预期结果](examples/README.md) 随仓库维护，包含基础功能、约束拒绝、重启验证和批量导入。`testcase.yml` 已配置必做测例类别，但当前骨架还不能通过这些数据库功能测例。
