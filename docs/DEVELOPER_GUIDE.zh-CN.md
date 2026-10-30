# 从页式存储到 SQL 执行：学生开发者的数据库实现手册

适用项目：单用户、多数据库的关系型数据库管理系统实验。参考语言：C++17。资料核对日期：2026-10-09。

本手册以 [THU 数据库系统概论实验教程](https://thu-db.github.io/dbs-tutorial/) 为需求依据，把模块介绍进一步展开成可执行的开发步骤。读者应了解基本 SQL、数组、链表、树、哈希表和文件读写；不要求事先实现过编译器或数据库。

**文中的“课程约定”来自官方资料，“建议方案”是本手册给出的工程设计。** 接口和二进制布局是设计草图，并非附件代码的原样接口，也不是已经完成、编译验证的实现。课程评分、测例与学期安排以教学组最新公告为准。文法能解析某个功能，不代表该功能属于必做范围。

## 阅读导航

1. [目标与需求边界](#目标与需求边界)
2. [开发顺序与完成标准](#开发顺序与完成标准)
3. [系统架构与模块职责](#系统架构与模块职责)
4. [工程环境与目录](#工程环境与目录)
5. [公共类型与二进制编码](#公共类型与二进制编码)
6. [页式文件管理](#页式文件管理)
7. [缓冲池与页面生命周期](#缓冲池与页面生命周期)
8. [定长记录与堆文件](#定长记录与堆文件)
9. [变长记录与空间管理](#变长记录与空间管理)
10. [磁盘 B+ 树索引](#磁盘-b-树索引)
11. [目录元数据与 DDL](#目录元数据与-ddl)
12. [完整性约束与写入一致性](#完整性约束与写入一致性)
13. [SQL 解析与语义绑定](#sql-解析与语义绑定)
14. [扫描算子与查询计划](#扫描算子与查询计划)
15. [连接算法与多表查询](#连接算法与多表查询)
16. [增删改的执行流程](#增删改的执行流程)
17. [命令行协议与批量导入](#命令行协议与批量导入)
18. [选做功能与优化路线](#选做功能与优化路线)
19. [测试与验收](#测试与验收)
20. [性能分析与故障定位](#性能分析与故障定位)
21. [协作、报告与最终检查](#协作报告与最终检查)
22. [术语速查](#术语速查)

建议第一次通读目标、架构和命令行协议；之后按照开发顺序推进。遇到某个底层问题时，回到对应章节的不变量和失败情形，而不是只阅读伪代码。

<a id="目标与需求边界"></a>
## 1. 目标与需求边界

### 1.1 最终要交付什么

课程的目标是从磁盘数据组织出发，实现可接收 SQL、管理多个数据库、完成关系数据操作的单用户 DBMS。核心模块包括记录、索引、系统管理和查询处理；页式文件管理可以自行实现，也可以使用附件参考代码。解析器可以利用给定文法生成。[官方依据：实验概述](https://thu-db.github.io/dbs-tutorial/chapter-0/0-1-intro/)

在工程上，一个可验收的最小系统应该形成以下闭环：

```text
启动程序 → CREATE DATABASE → USE → CREATE TABLE
        → INSERT / LOAD → SELECT / UPDATE / DELETE
        → 正常退出 → 再次启动 → 查询仍然存在的数据
```

SQL 正确、文件能读、程序能编译分别只是局部完成。只有上面这条链路全部可用，学生才能真正验证各层接口是否配合正确。

### 1.2 需求对照表

| 项目 | 基础实现应覆盖 | 实现建议与范围提醒 |
| --- | --- | --- |
| 使用场景 | 单用户、多数据库 | 单进程顺序执行足够；先完成生命周期管理 |
| 数据类型 | `INT`、`FLOAT`、`VARCHAR(n)` | 分别采用 `int32_t`、`double`、有长度限制的字符串 |
| 字符串存储 | 定长或变长均可 | 首版选择定长；变长另设布局，不混用解码器 |
| 记录操作 | 插入、读取、删除、更新、扫描 | 记录以 RID 标识；把行编码和页操作分开 |
| 索引 | 整数列及整数列组合的 B+ 树 | 单独的磁盘文件；修改表时同步维护 |
| 约束 | 主键、外键及组合约束 | 被引用列是主键；基础主外键类型为整数 |
| 基础条件 | 比较、`AND` | 同一比较器贯穿全表扫描、索引和约束 |
| 连接 | 两表等值连接 | 使用逗号分隔的隐式连接；多表连接列为选做 |
| 系统管理 | 数据库、表、索引和约束的管理 | `ALTER` 约束操作也要检查已有数据 |
| 运行方式 | 交互、批处理、两种导入入口 | 前端格式化器独立于后端执行逻辑 |
| 重启 | 正常退出后保持数据 | 明确刷新顺序；课程不要求崩溃一致性 |

类型和记录长度依据 [记录管理概述](https://thu-db.github.io/dbs-tutorial/chapter-2/intro/)；索引、主外键类型依据 [索引管理概述](https://thu-db.github.io/dbs-tutorial/chapter-3/intro/)；基础与选做的测试边界参见 [CI 平台说明](https://thu-db.github.io/dbs-tutorial/ci/platform/)。

聚合、分组、排序、模糊匹配、嵌套查询、多表连接及其优化、`UNIQUE`、日期和完整 NULL 功能属于需要单独核对的选做路线。NULL 位图从首版预留很便宜，即使尚未完成 NULL 选做，也应避免把 NULL 混同于整数 0 或空字符串。不要依据 `SQL.g4` 中出现了 `GROUP BY`，就把完整聚合实现列为首版依赖。

### 1.3 文法兼容性比“像 MySQL”更重要

官方后端举例包含一些展示性的 MySQL 写法。实现前应逐条对照附件文法：实际附件使用表级 `PRIMARY KEY (...)`；`INSERT` 基础语法不指定列；连接使用 `FROM A,B WHERE A.x=B.y`；`UPDATE` 文法要求 `WHERE`。正文示例均按核对过的附件形式编写。[官方依据：后端约定](https://thu-db.github.io/dbs-tutorial/chapter-0/0-2-backend/)、[文法解释](https://thu-db.github.io/dbs-tutorial/explanation/intro/)

下列语句作为本手册的基础模型：

```sql
CREATE TABLE student (id INT NOT NULL, name VARCHAR(32) NOT NULL, age INT, gpa FLOAT, PRIMARY KEY (id));
CREATE TABLE course (id INT NOT NULL, title VARCHAR(32) NOT NULL, PRIMARY KEY (id));
CREATE TABLE enrollment (student_id INT NOT NULL, course_id INT NOT NULL, grade FLOAT, PRIMARY KEY (student_id, course_id), FOREIGN KEY fk_enrollment_student(student_id) REFERENCES student(id), FOREIGN KEY fk_enrollment_course(course_id) REFERENCES course(id));
```

这里所有主外键都是整数，组合主键也完全由整数组成，适合基础实现。

### 1.4 资源约束如何影响设计

官方当前运行说明给出约 3600 秒、256 MB 内存、10 GB 磁盘和一个 CPU 核的运行约束；查询结果的约定大小不超过 32 MB。数据目录应位于运行工作目录之下；测试期间可能正常退出并重启进程。[官方依据：运行要求](https://thu-db.github.io/dbs-tutorial/ci/run/)

建议先使用 64 MiB 缓冲池，为解析器、行对象、查询临时空间、标准库和运行时保留余量。后续通过实测增加到 96 或 128 MiB。不要把“最终结果不超过 32 MB”理解成“连接中间结果也不会超过 32 MB”，也不要把逻辑数据大小直接等同于 `vector<Row>` 的实际内存。

运行说明采用虚存限制，因此测量时同时关注进程虚拟地址空间和常驻内存，例如 Linux 的 VmSize/VmPeak 与 RSS；只看 RSS 低于 256 MB 并不足以证明满足约束。解析库、线程栈和分配器预留都可能增加虚拟空间。

数据规模说明涉及不同边界：记录管理章节对基础记录各列最大长度之和给出 2048 字节限制；FAQ 另外描述表数、列数、列名、单列长度和总数据量。实现布局时以完整记录长度检查为准，并保留越界报错。[规模参考：FAQ](https://thu-db.github.io/dbs-tutorial/faq/)

<a id="开发顺序与完成标准"></a>
## 2. 开发顺序与完成标准

### 2.1 推荐里程碑

| 阶段 | 具体产物 | 完成标准 |
| --- | --- | --- |
| M0 协议骨架 | 参数解析、读取 SQL、结果结构、输出器 | 空表、错误、`rows=0`、EOF 均可稳定处理 |
| M1 页与缓冲池 | 页式 I/O、缓存、刷新与关闭 | 多文件、淘汰脏页、关闭重开后字节一致 |
| M2 记录 | 行编码、槽位、RID、扫描 | 跨多页插入；删后复用；改后重开数据正确 |
| M3 最小 SQL 闭环 | 数据库、表、全表扫描、增删改 | [最小示例](../examples/mvp.sql)产生预期结果，不依赖索引、约束或连接 |
| M4 索引 | B+ 树、建索引、索引扫描 | 分裂、借位、合并、重复键和范围边界正确 |
| M5 约束 | 主键、外键、反向依赖、约束 DDL | 非法写入后表和索引完全保持合法状态 |
| M6 连接与导入 | 两表连接、两种导入、索引维护 | 能处理大于内存的数据，不全表驻留内存 |
| M7 基础验收 | 官方本地测试、重启、资源测量 | 所有基础 flags 实际启用并通过 |
| M8 选做 | 每次一个独立功能 | 新测例通过，基础功能回归通过 |

先让全表扫描完成所有基本 DML，再增加索引，可以把查询正确性和树结构正确性分别验证。解析器和批处理输出应提前接入，因为集成测试会穿过整个系统。

M3 使用 mvp 示例独立验证；完成 M4～M6 后再执行 [完整基础示例](../examples/smoke.sql)。后者包含主外键、显式索引和两表连接，适合模块集成验收。

### 2.2 每个模块交付四样东西

1. 接口：参数、返回值、错误、资源所有权和有效期。
2. 不变量：任何公开操作前后必须成立的条件。
3. 最小验证：能区分“看起来能运行”与“确实正确”的边界输入。
4. 调试信息：页号、RID、树结构或执行计划等可观察证据。

例如缓冲池的接口返回页保护对象，不变量是被保护的页不可淘汰，验证是三帧缓存读写十页，调试信息是命中、淘汰和脏页写回计数。

### 2.3 时间紧张时的取舍

先保证持久化、完整性约束、CSV 输出和真正的索引访问；这些错误会使大量上层测例一起失败。基础功能没有闭环前，暂停 GUI、并行执行、自定义网络协议、复杂代价模型和多用户事务等扩展。

若小组有三人，可分别负责存储与记录、索引与约束、解析与执行；但每位开发者都应独立跑通一个 SQL 从输入到磁盘的路径。目录元数据和接口约定需要共同维护，不能等集成时再协商页号含义。

<a id="系统架构与模块职责"></a>
## 3. 系统架构与模块职责

### 3.1 一条 SQL 的处理路径

```mermaid
flowchart TD
    CLI[命令行输入] --> Parser[ANTLR 解析]
    Parser --> AST[拥有自身数据的 AST]
    AST --> Binder[名称解析与类型检查]
    Binder --> DDL[系统管理与约束 DDL]
    Binder --> Planner[查询计划选择]
    Planner --> Executor[扫描、过滤、连接与增删改]
    DDL --> Catalog[目录元数据]
    Executor --> Catalog
    Executor --> Constraint[约束检查]
    Executor --> Heap[堆文件与记录编码]
    Executor --> Index[B+ 树索引]
    Constraint --> Index
    Heap --> Buffer[缓冲池]
    Index --> Buffer
    Buffer --> File[页式文件管理]
    File --> Disk[磁盘文件]
    DDL --> Result[统一执行结果]
    Executor --> Result
    Result --> Formatter[交互或批处理输出]
```

此图是本手册的建议分层。目录元数据既服务 DDL，也提供 DML 所需 schema；它并不只是一个命令行变量。

### 3.2 模块边界

| 模块 | 输入与输出 | 主要职责 | 应避免的依赖 |
| --- | --- | --- | --- |
| FileManager | 文件 ID、页号、页字节 | 精确读写、文件创建关闭 | SQL、列类型 |
| BufferPool | 页面定位、PageGuard | 页驻留、pin、dirty、替换 | 行内容、约束 |
| RecordCodec | schema、Row、字节 | 编码解码、列偏移 | I/O、SQL 文本 |
| HeapFile | Row 或 RID | 槽位、空闲页、行扫描 | 前端输出、索引选择 |
| IndexManager | 键、RID、范围 | 树结构、索引游标 | 外键错误格式 |
| CatalogManager | 对象 ID、定义 | schema、依赖、文件归属 | 直接解析用户 SQL |
| Binder | AST、目录 | 表列解析、类型和语义检查 | 逐页扫描 |
| Planner | 绑定后的查询 | 访问路径、连接次序 | CSV 格式 |
| Executor | 计划、执行上下文 | 运算、约束、索引维护 | ANTLR 节点指针 |
| Formatter | Result、运行模式 | 协议、表头、数值格式 | 修改数据 |

### 3.3 最小接口草图

```cpp
// 设计草图：具体错误处理与容器类型由项目统一决定。
class HeapFile {
public:
    RID insert(const Row& row);
    Row get(RID rid);
    void update(RID rid, const Row& row); // 本接口约定成功后 RID 不变
    void erase(RID rid);
    std::unique_ptr<RowCursor> scan();
};

class BPlusTree {
public:
    void insert(const IndexKey& key, RID rid);
    bool erase(const IndexKey& key, RID rid);
    std::unique_ptr<IndexCursor> range(const KeyRange& range);
};

class Engine {
public:
    ExecutionResult execute(const Statement& statement);
    void shutdown(); // 可报告刷新失败；正常退出时显式调用
};
```

约束检查不能只写在 `Engine::executeInsert` 里：更新、添加约束和导入也会触及相同语义。建议独立提供 `validateNewRow`、`validateDelete`、`validateExistingRows` 等服务。

<a id="工程环境与目录"></a>
## 4. 工程环境与目录

### 4.1 工具选择

建议使用 Linux、C++17、CMake、编译器调试符号，以及 ANTLR4 C++ runtime。教程容器当前说明以 Debian 12、GCC 12.2.0、CMake 3.25.1 为基础。依赖应能在课程容器内取得或从源码构建，避免依赖构建时访问校外网络。[官方依据：容器环境](https://thu-db.github.io/dbs-tutorial/ci/env/)

固定 ANTLR 工具和 runtime 的兼容版本，保存版本号与文法 SHA-256；不要一端随意升级、另一端继续使用旧生成代码。对版本敏感的生成器 API，直接按照所选版本的头文件适配。正文不依赖某个版本的 `visit` 返回类型。

建议开发构建命令如下；这些命令需要在你建立实际项目后使用：

```bash
cmake -S . -B build-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build-debug -j2
ctest --test-dir build-debug --output-on-failure
```

项目可以提供 `ENABLE_SANITIZERS` 选项，在 Debug 目标上同时配置编译和链接的 `-fsanitize=address,undefined`。ASan 需要额外内存，不能用启用 ASan 的进程判断是否符合正式 256 MB 约束。性能测量使用 Release 构建。

### 4.2 建议项目结构

本仓库现已按下面的模块建立 C++17 工程骨架，实际工程根目录是 `IDBS/`，构建和已实现能力见 [构建与工程结构](BUILD.zh-CN.md)。后文的 DBMS 接口仍为逐步实现的设计建议。

```text
IDBS/
├── CMakeLists.txt
├── CMakePresets.json        # 本仓库提供 Debug/Release 预设
├── testcase.yml             # 以课程实际发放配置为准
├── grammar/SQL.g4
├── generated/               # ANTLR 生成代码
├── third_party/             # 可离线构建的依赖及许可证
├── include/db/
│   ├── common/
│   ├── storage/
│   ├── record/
│   ├── index/
│   ├── catalog/
│   ├── parser/
│   └── execution/
├── src/                     # 与 include 按模块对应
├── tests/{unit,integration,sql}/
├── tools/                   # dump-page、dump-tree 等调试工具
├── docs/
└── data/                    # 运行时生成，不提交
```

`generated/` 可提交或构建时生成，但必须只选择一个可重复的流程；提交生成代码不等于可以提交预编译的 DBMS 作为课程交付。忽略 `build*/`、数据库文件、测试临时目录与大数据集。

### 4.3 构建目标建议

把 `db_storage`、`db_record`、`db_index`、`db_catalog`、`db_execution` 组成库目标，`mydb` 只承担装配和入口逻辑。这样可以单独测试页和树，不需要每次都启动 SQL shell。

全项目统一警告选项，例如 `-Wall -Wextra -Wpedantic`。不要为了隐藏旧参考代码的警告关闭整个项目的警告；可以对第三方目标分别设置。新模块若出现未初始化、符号转换或窄化警告，应立即核对其磁盘格式是否正确。

<a id="公共类型与二进制编码"></a>
## 5. 公共类型与二进制编码

### 5.1 首先统一所有 ID

```cpp
using FileId = std::uint64_t; // 进程内逻辑 ID，区别于操作系统 fd
using PageId = std::uint32_t;
using SlotId = std::uint16_t;
using TableId = std::uint64_t;
using IndexId = std::uint64_t;

struct RID {
    PageId page;
    SlotId slot;
};

constexpr PageId kInvalidPage = UINT32_MAX;
constexpr std::size_t kPageSize = 8192;
```

RID 在所属表内部定位记录，因此跨表使用时应另外携带 `TableId`。磁盘上的 RID 建议显式编码为 6 字节，而不是写入 `sizeof(RID)`；编译器可能把这个结构体扩展为 8 字节。

给每个术语一个含义：PageId 是文件内页号，FrameId 是缓冲池内槽号，SlotId 是记录页内槽号。混用这些编号往往不会立即崩溃，却会读取错误数据。

### 5.2 Value、schema 与 Row

```cpp
using Value = std::variant<std::monostate, std::int32_t, double, std::string>;
using Row = std::vector<Value>; // 教学阶段易用；优化时可换为紧凑行视图

struct ColumnDef {
    std::string name;
    DataType type;
    std::uint32_t max_length;
    bool declared_not_null;
    std::optional<Value> default_value;
};
```

`monostate` 表示 NULL。`default_value` 未设置、设置为 NULL、设置为具体值分别是不同状态。有效可空性还受主键约束影响，可计算为 `declared_not_null || belongsToPrimaryKey`，避免删除主键时误删用户显式声明的 `NOT NULL`。

对输入先做数量、类型、范围和长度检查，再序列化。SQL 整数字面量可先解析到更宽的有符号类型，检查 `INT32_MIN..INT32_MAX` 后转换；不能先转成 `int32_t` 再检查。

### 5.3 不直接保存 C++ 对象内存

下列内容不能原样写入文件：`std::string`、`std::vector`、指针、`bool` 的假定布局，以及含填充字节的 C++ 结构体。建议为每种磁盘结构列出字段偏移、宽度、字节序和版本，并使用显式 `readU32`、`writeU32` 等函数。

若选择小端整数编码，示意函数如下：

```cpp
void writeU32(std::byte* dst, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) {
        dst[i] = std::byte((value >> (8 * i)) & 0xffu);
    }
}
```

调用前检查 `offset + width <= buffer_size`；为防加法溢出，可写成 `offset <= size && width <= size - offset`。有符号整数应明确采用怎样的位表示；浮点数可先以 `memcpy` 取得 64 位位模式，再按约定字节序保存，并检查实现是否提供所需表示。

用 `memcpy` 读写数值，或者逐字节编码；不要在任意页内地址上把 `char*` 强转为 `double*` 再解引用，这可能违反对齐和别名规则。字符串比较、数值比较、NULL 判断应由一个公共 Value 层提供。

### 5.4 错误的传播

建议内部错误携带结构化类型，例如 `ObjectNotFound`、`TypeMismatch`、`DuplicateKey`、`ForeignKeyViolation`、`InvalidPrimaryDefinition`、`IoFailure`。前端再把错误类型转换成课程要求的字符串。

可恢复的用户错误回到读取下一条 SQL 的循环；I/O 写回失败则必须保留错误状态并报告，不能清除 dirty 位后继续声称数据已落盘。显式 `shutdown()` 的错误应影响进程退出状态，析构函数仅做不抛异常的兜底清理。

<a id="页式文件管理"></a>
## 6. 页式文件管理

### 6.1 页号与文件偏移

采用 8192 字节页是本手册的建议，与教程第一章和附件参考实现的示例保持一致；教程记录章节也使用 4096 字节举例，不能把两个值混写到同一文件中。[官方依据：页式文件系统](https://thu-db.github.io/dbs-tutorial/chapter-1/1-2-page/)

```text
page_offset = uint64(page_id) × page_size
byte_offset = page_offset + offset_in_page
```

先提升到 64 位再乘。读取既有页时，页号应小于已分配页数；创建新页必须通过分配接口执行，不能把意外越界读取静默解释为一页零。

### 6.2 文件管理接口

建议提供 `create`、`open`、`readPage`、`writePage`、`allocatePage`、`close`、`remove`。读写既有文件时不能使用会截断原文件的模式；创建新表时不应悄悄覆盖同名表。

Linux 上可使用 `pread/pwrite` 指定偏移，避免共享文件位置导致模块相互干扰。若采用 `fstream`，需要正确处理读写位置、流状态，以及短读后恢复；始终以二进制模式操作。

完整读页的伪代码：

```text
readExact(fd, offset, dst, n):
    done = 0
    while done < n:
        count = pread(fd, dst + done, n - done, offset + done)
        if interrupted: retry
        if count < 0: report IO error
        if count == 0: report unexpected end of allocated page
        done += count
```

写页同样循环直到写完；`write` 返回非负值并不保证写完了一整页。只有分配新页时，才允许初始化一页全零的内容并扩大文件。

### 6.3 文件首部与页分配

建议第 0 页为文件头，数据页从第 1 页开始。文件头保存 magic、格式版本、页大小、页数，以及该文件类别的附加字段。堆文件还保存记录长度、空闲页链表头；索引文件保存根页号和空闲节点链表头。

| 首部检查 | 避免的问题 |
| --- | --- |
| magic 与文件类别 | 把索引当记录文件解读 |
| format_version | 用新版代码误读旧版布局 |
| page_size | 页号正确但偏移错误 |
| page_count 与文件长度 | 截断文件、错误扩展 |
| 必需字段的范围 | 错误根页号、循环链表 |

`allocatePage()` 应返回一个唯一的新页号，并确保对应磁盘空间和头部信息在正常退出后可恢复。若采用延迟写回的新页，还要明确哪些分配状态保存在内存，退出时如何与文件长度一致。

### 6.4 文件关闭和删除

关闭普通文件的顺序是：结束使用者与游标 → 写回该文件脏页 → 使缓冲池中的页面定位失效 → 关闭操作系统句柄。删除文件应先停止上层访问并关闭相关句柄，然后删除磁盘文件；不要让后台或遗留游标再把旧页写回来。

给逻辑 FileId 使用单调递增编号，或者加入 generation；即使操作系统复用了同一个 fd，缓冲池也不会误认为它仍指向旧文件。页面映射键必须同时包含文件 ID 与页号。

### 6.5 必须验证的边界

使用两个文件，各写入页号相同、内容不同的页；交替读取，确认不会串页。再写入超出缓存容量的页数，关闭后逐页重读。额外检查打开不存在的文件、读取未分配页、短文件和重复关闭时的错误。

如果使用课程附件参考文件系统，启动时需要按参考用法调用 `MyBitMap::initConst()`；遗漏会导致多文件哈希问题。还应理解参考实现的 `release` 和 `writeBack` 区别，不能把丢弃脏页当成正常关闭。[官方提醒：FAQ](https://thu-db.github.io/dbs-tutorial/faq/)

<a id="缓冲池与页面生命周期"></a>
## 7. 缓冲池与页面生命周期

### 7.1 数据结构

教程采用缓存、副本修改、dirty 标志和写回策略，并介绍 LRU 等替换算法。[官方依据：文件缓存管理](https://thu-db.github.io/dbs-tutorial/chapter-1/1-3-buffer/)

建议每个 frame 包含以下内容：

```text
page_bytes[8192]
file_id、page_id
valid、dirty
pin_count
LRU 链表中的位置
```

此外维护 `(FileId, PageId) → FrameId` 的哈希表、空闲 frame 队列，以及仅包含可淘汰 frame 的 LRU 链表。首版可把“不在使用中”定义为 `pin_count == 0`，在最后一次 unpin 时把 frame 放到最近位置。

缓存主体空间大约为 `frame_count × page_size`，但还要加哈希表、链表和 frame 元信息。建议启动时输出实际容量到 stderr，并允许测试时改成 3～8 帧。

### 7.2 fetch 的完整过程

```text
fetch(file, page):
    if page_table contains (file, page):
        frame = lookup(...)
        if frame.pin_count == 0: remove frame from evictable LRU
        frame.pin_count += 1
        return PageGuard(frame)

    frame = take free frame, otherwise choose LRU victim
    if no evictable frame exists: report BufferPoolExhausted
    if victim is valid and dirty:
        write old page completely
        only after success, clear dirty
    if victim is valid: remove old mapping
    load requested page; do not publish mapping before successful load
    initialize file/page metadata, valid=true, dirty=false, pin_count=1
    publish new mapping
    return PageGuard(frame)
```

缺页读取失败时，把 frame 留在明确的无效状态并回收；不让哈希表指向半初始化内容。淘汰失败时保留旧页身份和 dirty 状态，避免丢失尚未写回的数据。

### 7.3 pin 为什么必不可少

考虑没有 pin 的实现：

```text
读取父节点，获得指向 frame 的裸指针
读取子节点，触发淘汰，恰好复用父节点的 frame
继续使用父节点指针，实际修改了子节点
```

这类错误常在小数据下消失，在树变高或缓存变小时出现。pin 表示一个调用方正在使用该页，即便程序只有一个线程，也需要这个语义。

建议采用只可移动的 RAII 对象 `PageGuard`：构造时持有 pin，析构时 unpin，不能复制。只读 guard 返回只读视图；写 guard 在请求可写字节时标记 dirty。析构不要进行可能抛异常的磁盘写回。

从 guard 得到的 `span`、指针或 RowView 都不能比 guard 活得更久。游标可以保存页号和槽号，但应在切换页前解码成拥有数据的 Row，或者明确把 guard 随输出视图一起转移给消费者。

这里的 span 指不拥有内存的连续区域视图。C++17 可使用指针与长度的自定义视图；`std::span` 需要 C++20，采用它时应同步调整项目的语言标准。

### 7.4 pin 数量与递归树操作

不要沿 B+ 树搜索路径一直 pin 住全部节点。可保存祖先页号，分裂回溯时再获取；通常只需同时持有当前页、兄弟页和父页。若规定最少需要若干帧，应在配置时检查，不让递归过程卡在没有可淘汰页的状态。

一个扫描算子一般只 pin 当前页；对单条记录调用 `get` 时使用短生命周期 guard。索引扫描回表期间也不要永久 pin 已经扫描完的叶页。

### 7.5 flush 与失效

`flushPage` 写回并保留驻留状态；`evict` 写回必要的脏页并移除映射；`discard` 仅供已经决定删除其文件或放弃其内容的受控路径。三者应使用不同函数名。

`flushFile` 逐一刷新指定文件的有效脏页。关闭文件前必须确保没有使用者仍持有 guard；如果还有 pin，应返回明确错误或在关闭上层使用者后重试。切换数据库时先关闭游标，再刷新和关闭旧库对象。

### 7.6 调试断言与测试

每次映射变化后检查：有效 frame 的身份与哈希表一致；一个文件页最多对应一个 frame；LRU 中所有 frame 的 pin 都为 0；dirty 只能出现在有效 frame 上；pin 不会下溢。

用容量为 3 的缓存完成以下操作：写 10 页、重新读取、同时打开两个文件、临时 pin 两页并淘汰第三页、释放全部 guard 后关闭。分别比较实际磁盘内容和预期内容，而不只检查读缓存时返回的值。

<a id="定长记录与堆文件"></a>
## 8. 定长记录与堆文件

### 8.1 行编码方案

教程给出“NULL 位图 + 各列数据”的定长记录布局，允许 `VARCHAR` 采用定长存储。[官方依据：定长记录](https://thu-db.github.io/dbs-tutorial/chapter-2/fixed/)

本手册建议如下编码：NULL 位图每列 1 bit；INT 4 字节；FLOAT 8 字节；`VARCHAR(n)` 使用 2 字节实际长度和 n 字节载荷，未使用字节补零。2 字节长度的容量需在 schema 检查时验证。长度字段可以准确区分空字符串、内容和补零，不依赖尾部 `\0`。

```text
R = ceil(column_count / 8) + sum(physical_column_width)
student: 1 + 4 + (2 + 32) + 4 + 8 = 51 字节
```

NULL 字段对应的载荷建议全部清零，解码时以 NULL 位图为准；逻辑相等比较仍应比较 Value，不能把磁盘字节相同当作唯一标准。位图规定 bit=1 表示 NULL，并在全项目保持一致。

schema 建立时预计算每列偏移，解码不必每次从头累计长度。扫描若只需要两列，可以只解码过滤条件和输出需要的列，但先完成完整行解码再优化更容易排查问题。

### 8.2 数据页布局与容量公式

建议固定 32 字节页头、紧跟槽占用位图，再依次排列固定长度记录：

```text
低地址                                                       高地址
| 32B 页头 | ceil(S/8)B 槽位图 | slot 0 | ... | slot S-1 | 空余 |
```

页头至少保存页面类型、槽容量 S、有效记录数、空闲链表前后页号和链表成员标志；余下字节预留。槽位图的 bit=1 表示有效记录，与行 NULL 位图是两套不同结构。

求最大 S，使：

```text
32 + ceil(S / 8) + S × R <= 8192
```

对 51 字节记录，S=159：`32+20+159×51=8161`；S=160 超出页大小。最容易犯的错误是先算 `floor((8192-32)/R)`，随后忘记为槽位图扣除空间。

记录地址为 `32 + ceil(S/8) + slot_id×R`。访问前检查页类型、槽号范围及占用位；访问已删除记录必须报错，不能直接反序列化残留字节。

### 8.3 空闲页链表

首版只需要一个包含所有“还有空槽的页”的双向链表。文件头保存链表首页，数据页保存前后链接及成员标记。所有数据页仍可按页号顺序扫描，无需另外维护满页链表。

插入步骤：

1. 行编码成功后查看空闲链表头；没有空闲页则分配并初始化新页。
2. 在槽位图中寻找首个 0 bit，计算记录地址。
3. 写入编码内容，设置占用位，增加记录数，标记 dirty。
4. 页从未满变为满时，从空闲链表移除；更新邻居与文件头。
5. 返回 RID。所有受影响页的改变都应进入同一个操作上下文。

删除步骤：验证 RID 有效 → 清占用位 → 减少记录数 → 如删除前为满页，把该页加入空闲链表。清除载荷可方便调试，但是否有效由占用位决定。

链表操作应单独实现为 `linkFreePage` 与 `unlinkFreePage`，统一处理链首、链尾和唯一成员。不要在插入、删除和分配三个位置重复写三套链接更新逻辑。

### 8.4 更新与 RID 稳定性

定长记录可直接覆盖原槽。行宽固定，字符串变长也只改变槽内的实际长度与载荷，RID 不变。修改索引列时，上层维护旧索引项和新索引项；HeapFile 本身不应猜测哪些索引存在。

删除后复用同一个槽会使旧 RID 指向新记录。单用户顺序执行下，只要及时删掉所有旧索引项并销毁旧游标，这通常足够。若未来允许长寿命 RID 或异步操作，可扩展 RID generation，但要同时改变磁盘编码与索引格式。

### 8.5 扫描游标

游标保存当前页号和下一个槽号，每次 `next` 跳过无效槽；页扫完后释放 guard，读取下一数据页。只读扫描不触发文件扩展。

扫描用于查询时尽量返回流式结果；扫描用于增删改时，不能让正在变化的索引结构决定后续遍历位置。更新的目标确定方法见后文。

### 8.6 记录层验证

验证编码后再解码，结果与原行逻辑相同；测试最长字符串、空字符串、INT 边界、带小数的 FLOAT 和 NULL 位图的跨字节边界。插入超过两页容量的数据，删除首尾槽后重新插入，确认复用发生且剩余记录不变。

文件关闭重开后，schema、记录数、空闲链表和 RID 访问均应正确。可以先以一个内存映射 `RID → Row` 为测试模型，但正式记录不应整体保存在该映射中。

<a id="变长记录与空间管理"></a>
## 9. 变长记录与空间管理

### 9.1 什么时候实现变长

如果多数 `VARCHAR(1024)` 实际只有十几个字节，定长存储会显著增大表和扫描 I/O。变长存储改善空间效率，但引入碎片、页内整理和更新迁移。建议先完成定长版，让上层只依赖 Row/RID，再替换内部布局。[官方参考：变长记录](https://thu-db.github.io/dbs-tutorial/chapter-2/variable/)

### 9.2 建议记录与页面格式

变长记录可以包含：NULL 位图、固定字段、变长字段边界数组、字符串载荷。为各个变长字段保存结束偏移；连续相同偏移可表示零长度字段，NULL 仍由位图判断。

建议槽页采用前部记录、后部槽目录：

```text
| 页头 | row A | row B | 连续空闲空间 | slot 2 | slot 1 | slot 0 |
```

每个目录项固定为 8 字节：`offset:u16`、`length:u16`、`flags:u16` 和预留字段。页头保存 `slot_count`、`live_count`、`free_start`、`free_end` 和总可回收空间。由于当前页为 8192 字节，16 位页内偏移足够。

槽号决定记录身份；目录项决定当前字节位置。整理记录时移动载荷并更新目录偏移，槽号保持不变。无效槽优先复用，避免频繁增大目录。

### 9.3 判断能否插入

若存在可复用槽，需连续空间至少为 `row_length`；否则需 `row_length + slot_entry_size`。先检查连续空间，不足时检查总空闲空间，必要时执行页内整理，再重新判断。

页内整理可把有效行复制到临时页缓冲区，再按槽号写回紧凑布局，更新每个 offset；目录与槽号不重排。临时空间只是一个页，可以明确控制。

### 9.4 变长更新策略

按以下优先次序尝试：原位置长度允许则覆盖；页内还有空间则搬移记录且保留槽；整理后仍放得下则整理；仍放不下则必须迁移到另一页。

跨页迁移时要显式选择一种接口契约：

| 策略 | 返回给上层的结果 | 代价 |
| --- | --- | --- |
| RID 改变 | `UpdateResult{old_rid, new_rid}` | 必须替换所有索引项，包含键值未改变的索引 |
| 原槽保存转发 RID | 逻辑 RID 稳定 | 读取多一步，需处理转发清理和循环检测 |
| 限制到页内更新 | 无法容纳时明确报错 | 作为过渡实现，不能声称完整支持变长更新 |

本手册前面的 `HeapFile::update` 约定 RID 不变；如果选择迁移改变 RID，就应修改这个接口及所有调用方，不能只在记录模块内部悄悄更改位置。

### 9.5 空间搜索

首版可以按空闲字节区间维护链表；更进一步用页目录保存每页空间摘要。插入前仍需重新检查目标页，摘要不是可直接写入的授权。

维护空闲信息时要包含槽目录开销和碎片信息。区间量化如果只保留上界，就可能反复选中放不下记录的页；选中失败后应修正摘要并继续找下一页。树形 FSM 可作为后续优化，不必成为变长首版的前置条件。

<a id="磁盘-b-树索引"></a>
## 10. 磁盘 B+ 树索引

### 10.1 固定一种内部节点约定

本手册沿用教程的“每个孩子对应一个子树最大键”设计：内部项为 `(max_key, child_page)`，内部键数等于孩子数；查询选第一个最大键不小于目标的孩子。其他教材常用相邻子树间分隔键，代码规则不同，不能混合。[官方依据：B+ 树](https://thu-db.github.io/dbs-tutorial/chapter-3/btree/)

这里进一步把物理键定义为 `(用户键元组, RID)`，按照用户键字典序，再按 RID 排序，以便普通非唯一索引处理重复值。主键的唯一性仍按用户键检查，不能因为不同 RID 让重复主键通过。

### 10.2 节点布局与容量

建议每个节点占一页。32 字节头部保存节点类型、有效项数、父页号、叶页前后链接，剩余空间存固定宽度条目。父页号不是必需的，也可保存搜索路径；首版选择一种方案并持续维护。

| 节点类别 | 条目内容 | 单整数索引的建议编码大小 |
| --- | --- | --- |
| 叶节点 | `int32 key + RID` | 4+6=10 字节 |
| 内部节点 | `int32 key + RID + child_page` | 4+6+4=14 字节 |

因此示例最大容量分别为 816 和 582 项。组合索引的键宽变为 `4×列数`，必须重新计算容量。不要把 C++ 结构体的 `sizeof` 当作上述紧凑编码宽度。

容量达到上限后，新插入项先进入一个节点大小的临时容器，再分裂；不能在已满的磁盘页尾写入“第 M+1 项”后才判断溢出。

索引文件第 0 页保存格式版本、键定义、根页号、首叶页号、已分配页数和空闲节点链表。根变化时必须更新持久化头部。

首版建议让空树也有一个有效的根叶页：项数为 0，根页号等于首叶页号，前后叶指针均无效。最后一条记录删除后保留这一空根，可以让查找和再次插入共用普通叶页路径。

### 10.3 比较器和重复键

组合键逐列比较，例如 `(1,20)<(2,1)`、`(1,20)<(1,30)`。不能简单对整数的小端字节串执行 `memcmp`，那不会得到数值顺序，负数尤其容易出错。

索引键允许 NULL 时，需要单独规定其排序位置，或不为带 NULL 的键生成条目。若选择省略 NULL 条目，查询 `IS NULL` 就必须回退扫描；不能选择不完整的索引作为该谓词的唯一路径。

范围边界应由 `Bound{key, inclusive}` 和正负无穷标记表示。查询某个用户键 k 的全部重复项时，以 `(k, RID负无穷)` 查找首项，扫描到用户键不再等于 k。删除单条记录按 `(k,rid)` 定位，不能删除所有等于 k 的项。

### 10.4 查找与范围游标

```text
findLeaf(target_physical_key):
    page = root
    while page is internal:
        i = first index whose entry.max_key >= target
        if no such entry: i = last entry
        page = entry[i].child
    return page

lowerBound(target):
    leaf = findLeaf(target)
    i = first entry >= target
    if i reaches leaf end: move to next leaf and repeat
    return cursor(leaf, i), or end
```

查找可能落在没有答案的叶页，因此必须允许转到下一页。范围游标持续判断下界和上界的包含性；叶页链表用于递增遍历。查询 `>` 不应用 `value+1` 偷换，因为 INT 最大值会溢出，而且以后扩展类型也不成立。

### 10.5 插入与向上传播

```text
insert(key, rid):
    path = locate leaf for (key, rid)
    insert into sorted temporary entries
    if count <= leaf_capacity:
        serialize leaf
        propagate max change if needed
        return
    split leaf into left and right
    repair prev/next links, including old successor.prev
    replace parent's old child entry by (left.max,left) and (right.max,right)
    if parent overflows: split parent, continue upward
    if old root splits: allocate new root and persist root id
```

最大键发生变化，即使未分裂，也可能需要更新父节点。在“子树最大键”约定下，沿当前节点的父项更新；若父节点自身最大值也变化，继续向上，否则停止。

用逻辑容量 4 展示一次叶分裂：

```text
插入前叶页：[10,20,30,40]
插入 25 后临时项：[10,20,25,30,40]
分裂：左页 [10,20]，右页 [25,30,40]
父项：(20,左页)、(40,右页)
```

这些父项都保留在父节点；内部节点分裂也按孩子项切成两组。不要套用“把中间分隔键拿走”的另一种 B+ 树算法。移动内部孩子时更新其父页号。

上面的数值示例省略了 RID；实际父项的最大键包含完整物理键，重复用户键也能按 RID 分出边界。

### 10.6 删除、借位和合并

设某类节点最大容量为 M，建议非根最小项数为 `ceil(M/2)`，叶节点和内部节点分别计算。根叶允许为空；非叶根至少有两个孩子，只有一个时收缩。

删除精确 `(key,rid)` 后：

1. 若未下溢，修正子树最大键并结束。
2. 优先找同一父节点下相邻兄弟；仅叶链相邻并不足以说明可直接借位。
3. 左兄弟有多余项时，把其最后一项移到当前页首部；右兄弟有多余项时，把其第一项移到当前页尾部。
4. 更新两个孩子在父节点中的最大键；内部借位还需更新被移动孩子的父页号。
5. 无法借位时与一个兄弟合并，修复叶链，删除父节点中被释放孩子的项。
6. 父节点下溢则递归处理；非叶根剩一个孩子时使该孩子成为新根。

释放页加入空闲节点链表，其页号不能在仍有游标或 guard 使用时立刻复用。基础单用户系统可规定索引游标期间禁止结构修改；DML 提前确定目标，再执行修改。

为简化页号维护，合并时可统一保留左页、把右页内容并入左页并释放右页。若采用其他保留方向，应检查被释放页是否为首叶页并更新文件头。根收缩时将新根的父页号设为无效，再释放旧根；所有节点的叶链接、根页号与首叶页号都应在正常退出后保持一致。

若删除的是节点最大键，借位或合并后也必须重新计算祖先边界。许多树实现能成功查到早期数据，却查不到最后插入的最大值，就是遗漏了这个传播。

### 10.7 建立索引与索引归属

给既有表建索引时，首版逐行扫描并插入 B+ 树即可，复杂度约为 `O(N log N)`；全程只保留当前行和树路径。构建完成后才把索引标为可用并发布到目录。

优化版可以生成有界内存的 `(key,rid)` 排序段，外部归并后批量填叶页，再逐层建立内部页。若数据已经有旧索引，不能未经判断直接复制：列顺序、NULL 策略、RID 和比较器都必须一致。

批量构建不能只把前面的页填满、把少量剩余项放在尾页：非根尾页也必须满足最小项数。可在每层预先计算页数并均匀分组，或将最后两页重新分配；内部层同样处理，重新计算孩子最大键和父指针。只有最终单页根允许使用根的较小容量规则，空输入则建立前述空根叶页。

目录中保存 `origin = explicit / primary / foreign / unique`，或更一般的归属集合。主外键可能带来隐式索引；显式索引也可能复用同一底层文件。为降低首版复杂度，可以让不同来源使用独立文件，再在性能阶段引入引用计数。[管理语义参考：数据表管理文法](https://thu-db.github.io/dbs-tutorial/explanation/table/)

### 10.8 树验证器

建议为调试构建实现 `checkTree()`，独立扫描并验证：节点项有序、容量合法、所有叶深度相同、内部最大键等于对应子树实际最大键、孩子父指针正确、叶链无循环且顺序连续、没有页同时属于树和空闲链表。

使用测试配置把逻辑容量限制为 4 或 5，以几十条记录触发所有结构变化。加入正序、逆序、随机插入、大量重复值、精确删除一条重复记录、删除所有数据和关闭重开的组合测试。随机测试用 `multiset<(key,rid)>` 作为模型，在每次操作后比较全部叶项与范围结果。

最后验证索引与堆文件的一致性：树中的 RID 指向有效记录，取出的行重新生成的用户键与树条目一致；表中每个应当入索引的行都恰好有对应条目。

<a id="目录元数据与-ddl"></a>
## 11. 目录元数据与 DDL

### 11.1 一个可直接采用的文件布局

教程允许数据库对应目录，表、元数据和索引分为独立文件；元数据文件可以采用较简单的全文件读写方式。[官方依据：数据库管理](https://thu-db.github.io/dbs-tutorial/chapter-5/5-2-db/)、[数据表管理](https://thu-db.github.io/dbs-tutorial/chapter-5/5-3-table/)

建议布局如下：

```text
data/
├── catalog.json                 # 数据库清单、对象 ID 分配信息
└── campus/
    ├── catalog.json             # 本数据库的表、列、约束、索引定义
    ├── tables/
    │   ├── 1.heap
    │   ├── 2.heap
    │   └── 3.heap
    ├── indexes/
    │   ├── 4.bpt
    │   └── 5.bpt
    └── tmp/                     # 当前查询的排序段、目标 RID 等临时数据
```

JSON 是建议选项，也可以使用版本化二进制目录。若使用 JSON，需要明确依赖并提供源码构建方式。表与索引用 ID 命名，用户名称到 ID 的映射写在目录中，避免将表名直接拼接为路径。

