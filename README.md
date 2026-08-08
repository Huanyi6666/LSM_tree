[README.md](https://github.com/user-attachments/files/30856553/README.md)
# LSM-Tree 存储引擎

一个从零实现的 **LSM-Tree 存储引擎**（C++17，Windows / MinGW g++），作为学习项目逐步实现：SkipList → MemTable → WAL → SSTable（Block-based + Bloom Filter + CRC-32）→ Compaction → Range Scan → fsync 落盘。

> 这是一个**学习项目**：源码里的中文注释是作者逐步读懂代码后自己写下的理解笔记，配套的 teach-back 笔记在 `info/`，暂未上传。设计目标是"每一行都学懂"，不是生产级可用。

## 功能特性
[README.md](https://github.com/user-attachments/files/30856955/README.md)

- 核心操作：`put` / `get` / `remove`（墓碑删除）/ 范围查询 `scan`
- 内存写缓冲：`SkipList` 有序跳表，`MemTable` 写满后冻结刷盘
- 崩溃恢复：WAL（Write-Ahead Log）先写日志再写内存，进程崩溃后重放恢复
- 持久化顺序：**先 fsync SSTable → 再删 WAL**，保证已刷盘数据在任何时刻都不丢
- 磁盘格式：Block-based SSTable（v3），分块存储 + 块索引二分查找
- Bloom Filter：文件级布隆过滤器，快速排除不存在的 key
- CRC-32：每块校验和，读取时边读边算，检测磁盘静默损坏
- Compaction：合并所有 SSTable，去重并清理墓碑
- Range Scan：跨 MemTable + 所有 SSTable 的归并迭代器（MergeIterator）
- 单线程、无锁：写入路径简单直接，便于理解 LSM 核心思想
- C API：`lsm_api.h` 导出 DLL，可用 Python ctypes 直接调用

## 架构

```
   put/remove ──► LSMTree（总控制器）
                   ├─ WAL：先落日志，崩溃恢复用
                   └─ MemTable：内存有序写缓冲
                           │  写满 → 冻结 → flush
                           ▼
                    SSTable（不可变，0..N 个，新→旧）

   get   → MemTable → 找不到 → 逐个查 SSTable（新→旧）
           → Bloom 过滤 → 块索引二分 → 范围检查 → 读块验 CRC → 块内扫描
   scan  → MergeIterator 归并 MemTable + 所有 SSTable，去重、跳过墓碑
```

分层：

1. `SkipList<K,V>`（`engine/include/skiplist.h`）— 全 header 模板，单线程有序跳表
2. `MemTable` — PIMPL 包装 SkipList，只暴露 `get_raw`（不判断墓碑），墓碑判断在 `LSMTree::get`
3. `SSTable` — 磁盘有序文件，Block-based 格式
4. `LSMTree` — flush / compaction / scan 的总控制器

## 目录结构

```
engine/
├── include/            头文件
│   ├── skiplist.h      SkipList 模板（全 header）
│   ├── memtable.h      内存写缓冲（PIMPL）
│   ├── wal.h           预写日志（含格式说明）
│   ├── sstable.h       磁盘表（含 v3 文件格式注释）
│   ├── lsm_tree.h      总控制器（含架构注释）
│   └── lsm_api.h       C API（导出 DLL）
├── src/                实现
│   ├── memtable.cpp
│   ├── wal.cpp
│   ├── sstable.cpp     （最大的文件：Block + Bloom + CRC 都在这里）
│   ├── lsm_tree.cpp
│   └── lsm_api.cpp
└── tests/              test_*.cpp + 编译出的 test_*.exe
info/                   学习笔记（Obsidian vault）
build_dll.sh            构建 lsm_engine.dll 的脚本
.vscode/                VS Code 构建任务（tasks.json）
```

> 根目录 `backend/`、`tests/`、`app.cpp`、`liblsm_engine.a` 是早期 Python/FastAPI 阶段的遗留，与当前引擎无关。

## 构建与测试

环境要求：Windows + MinGW g++，`-std=c++17`，无第三方依赖。

构建 DLL（产物 `engine/lsm_engine.dll`）：

```bash
bash build_dll.sh
```

构建并运行单个测试（在仓库根目录）：

```bash
g++ -std=c++17 -Wall -Wextra -O0 -g -I engine/include \
    -o engine/tests/test_sstable.exe \
    engine/tests/test_sstable.cpp \
    engine/src/memtable.cpp engine/src/sstable.cpp engine/src/wal.cpp

./engine/tests/test_sstable.exe
```

测试清单（9 个可执行文件）：

| 测试 | 覆盖内容 |
|---|---|
| `test_skiplist` | SkipList 基本操作 |
| `test_memtable` | MemTable 读写 / 墓碑 / 迭代器 |
| `test_sstable` | SSTable 构建 / 查询 / 块索引 / CRC |
| `test_bloom` | Bloom Filter 误判率 |
| `test_wal` | WAL 追加 / 重放 / 崩溃恢复 |
| `test_lsm_tree` | put / get / remove / flush 全流程 |
| `test_compaction` | 合并去重 / 墓碑清理 |
| `test_scan` | 范围查询跨表归并 |
| `test_integrity` | 崩溃恢复完整性 + fsync 落盘 |

也可在 VS Code 中直接用构建任务（Ctrl+Shift+B，见 `.vscode/tasks.json`）。

## 使用示例（C++）

```cpp
#include "lsm_tree.h"
using namespace lsm;

// 数据目录 + MemTable 上限（默认 4MB）
LSMTree db("mydata", 4 * 1024 * 1024);

db.put("name", "tom");

std::string v;
if (db.get("name", v)) { /* v == "tom" */ }

// 范围查询：从 ≥ "a" 开始有序遍历
for (auto it = db.scan("a"); it.valid(); it.next()) {
    // it.key(), it.value()
}

db.remove("name");   // 墓碑删除
db.flush();          // 强制刷盘
db.compact();        // 合并 SSTable，清理墓碑
```

## 使用示例（C API / Python ctypes）

`engine/lsm_engine.dll` 导出纯 C 接口（`lsm_api.h`），Python 可直接加载：

```python
import ctypes

dll = ctypes.CDLL(r"engine\lsm_engine.dll")
dll.lsm_open.restype = ctypes.c_void_p
db = dll.lsm_open(b"mydata", 4 * 1024 * 1024)

dll.lsm_put(db, b"name", b"tom")

buf = ctypes.create_string_buffer(64)
rc = dll.lsm_get(db, b"name", buf, 64)   # rc == LSM_OK → buf.value == b"tom"

dll.lsm_close(db)
```

返回码：`LSM_OK = 0`，`LSM_NOTFOUND = -1`，`LSM_ERROR = -2`。

## 磁盘格式（SSTable v3）

```
Header 40B = magic(8) | version(4)=3 | entry_count(4) | block_size(4)
           | block_index_offset(8) | bloom_offset(8) | padding(4)

[Block 0]   块头(min_key/max_key/num_entries/data_bytes) + 条目 + CRC-32(4)
[Block 1]   ...
[Bloom]     num_hash(4) | bitmap_bytes(4) | bitmap
[Block Idx] num_blocks(4) + (min_key, block_offset(8)) × N，按 min_key 排序
```

查询路径：Bloom 过滤 → 块索引二分（最后一个 min_key ≤ key 的块）→ 范围检查（落在块间隙直接返回 false）→ 读块验 CRC → 块内顺序扫描。

## 持久化语义

- **进程崩溃**：`put` 先写 WAL（`fflush` 推进到操作系统页缓存）再写 MemTable，进程崩溃后重启重放 WAL 即可恢复，不丢已确认数据。
- **断电**：落盘粒度 = "一次 flush"。flush 时 `SSTable::build` 内部 `fsync` 后再删 WAL，保证已刷数据安全。
- 每条 `put` 不做 `fsync` 是有意的取舍（逐条落盘会让写入吞吐掉到极低，真实数据库用 group commit 折中）；想更严格可在 `LSMTree::put` 里加 `wal_->sync()`。

## 版本历史

| 版本 | 内容 |
|---|---|
| 基础实现 | LSM 骨架：SkipList + MemTable + 基本 flush |
| v0.2 | WAL 崩溃恢复 |
| v0.3 | Compaction（合并去重、清理墓碑） |
| v0.4 | Bloom Filter |
| v0.5 | Block-based 存储格式 |
| v0.6 | Range Scan（跨表归并迭代器） |
| v0.7 | CRC-32 块校验 |
| v0.8 | fsync 落盘（先刷 SSTable 再删 WAL） |
| v1.0 | 完整实现，测试全绿 |
| v1.1 | 学习笔记追加（skip_list / memtable / sstable） |
# LSM-Tree 存储引擎

一个从零实现的 **LSM-Tree 存储引擎**（C++17，Windows / MinGW g++），作为学习项目逐步实现：SkipList → MemTable → WAL → SSTable（Block-based + Bloom Filter + CRC-32）→ Compaction → Range Scan → fsync 落盘。

> 这是一个**学习项目**：源码里的中文注释是作者逐步读懂代码后自己写下的理解笔记，配套的 teach-back 笔记在 `info/`，暂未上传。设计目标是"每一行都学懂"，不保证生产级可用。

## 功能特性

- 核心操作：`put` / `get` / `remove`（墓碑删除）/ 范围查询 `scan`
- 内存写缓冲：`SkipList` 有序跳表，`MemTable` 写满后冻结刷盘
- 崩溃恢复：WAL（Write-Ahead Log）先写日志再写内存，进程崩溃后重放恢复
- 持久化顺序：**先 fsync SSTable → 再删 WAL**，保证已刷盘数据在任何时刻都不丢
- 磁盘格式：Block-based SSTable（v3），分块存储 + 块索引二分查找
- Bloom Filter：文件级布隆过滤器，快速排除不存在的 key
- CRC-32：每块校验和，读取时边读边算，检测磁盘静默损坏
- Compaction：合并所有 SSTable，去重并清理墓碑
- Range Scan：跨 MemTable + 所有 SSTable 的归并迭代器（MergeIterator）
- 单线程、无锁：写入路径简单直接，便于理解 LSM 核心思想
- C API：`lsm_api.h` 导出 DLL，可用 Python ctypes 直接调用
- Layer compaction暂未实现

## 架构

```
   put/remove ──► LSMTree（总控制器）
                   ├─ WAL：先落日志，崩溃恢复用
                   └─ MemTable：内存有序写缓冲
                           │  写满 → 冻结 → flush
                           ▼
                    SSTable（不可变，0..N 个，新→旧）

   get   → MemTable → 找不到 → 逐个查 SSTable（新→旧）
           → Bloom 过滤 → 块索引二分 → 范围检查 → 读块验 CRC → 块内扫描
   scan  → MergeIterator 归并 MemTable + 所有 SSTable，去重、跳过墓碑
```

分层：

1. `SkipList<K,V>`（`engine/include/skiplist.h`）— 全 header 模板，单线程有序跳表
2. `MemTable` — PIMPL 包装 SkipList，只暴露 `get_raw`（不判断墓碑），墓碑判断在 `LSMTree::get`
3. `SSTable` — 磁盘有序文件，Block-based 格式
4. `LSMTree` — flush / compaction / scan 的总控制器

## 目录结构

```
engine/
├── include/            头文件
│   ├── skiplist.h      SkipList 模板（全 header）
│   ├── memtable.h      内存写缓冲（PIMPL）
│   ├── wal.h           预写日志（含格式说明）
│   ├── sstable.h       磁盘表（含 v3 文件格式注释）
│   ├── lsm_tree.h      总控制器（含架构注释）
│   └── lsm_api.h       C API（导出 DLL）
├── src/                实现
│   ├── memtable.cpp
│   ├── wal.cpp
│   ├── sstable.cpp     （最大的文件：Block + Bloom + CRC 都在这里）
│   ├── lsm_tree.cpp
│   └── lsm_api.cpp
└── tests/              test_*.cpp + 编译出的 test_*.exe
info/                   学习笔记（Obsidian vault）
build_dll.sh            构建 lsm_engine.dll 的脚本
.vscode/                VS Code 构建任务（tasks.json）
```

> 根目录 `backend/`、`tests/`、`app.cpp`、`liblsm_engine.a` 是早期 Python/FastAPI 阶段的遗留，与当前引擎无关。

## 构建与测试

环境要求：Windows + MinGW g++，`-std=c++17`，无第三方依赖。

构建 DLL（产物 `engine/lsm_engine.dll`）：

```bash
bash build_dll.sh
```

构建并运行单个测试（在仓库根目录）：

```bash
g++ -std=c++17 -Wall -Wextra -O0 -g -I engine/include \
    -o engine/tests/test_sstable.exe \
    engine/tests/test_sstable.cpp \
    engine/src/memtable.cpp engine/src/sstable.cpp engine/src/wal.cpp

./engine/tests/test_sstable.exe
```

测试清单（9 个可执行文件）：

| 测试 | 覆盖内容 |
|---|---|
| `test_skiplist` | SkipList 基本操作 |
| `test_memtable` | MemTable 读写 / 墓碑 / 迭代器 |
| `test_sstable` | SSTable 构建 / 查询 / 块索引 / CRC |
| `test_bloom` | Bloom Filter 误判率 |
| `test_wal` | WAL 追加 / 重放 / 崩溃恢复 |
| `test_lsm_tree` | put / get / remove / flush 全流程 |
| `test_compaction` | 合并去重 / 墓碑清理 |
| `test_scan` | 范围查询跨表归并 |
| `test_integrity` | 崩溃恢复完整性 + fsync 落盘 |

也可在 VS Code 中直接用构建任务（Ctrl+Shift+B，见 `.vscode/tasks.json`）。

## 使用示例（C++）

```cpp
#include "lsm_tree.h"
using namespace lsm;

// 数据目录 + MemTable 上限（默认 4MB）
LSMTree db("mydata", 4 * 1024 * 1024);

db.put("name", "tom");

std::string v;
if (db.get("name", v)) { /* v == "tom" */ }

// 范围查询：从 ≥ "a" 开始有序遍历
for (auto it = db.scan("a"); it.valid(); it.next()) {
    // it.key(), it.value()
}

db.remove("name");   // 墓碑删除
db.flush();          // 强制刷盘
db.compact();        // 合并 SSTable，清理墓碑
```

## 使用示例（C API / Python ctypes）

`engine/lsm_engine.dll` 导出纯 C 接口（`lsm_api.h`），Python 可直接加载：

```python
import ctypes

dll = ctypes.CDLL(r"engine\lsm_engine.dll")
dll.lsm_open.restype = ctypes.c_void_p
db = dll.lsm_open(b"mydata", 4 * 1024 * 1024)

dll.lsm_put(db, b"name", b"tom")

buf = ctypes.create_string_buffer(64)
rc = dll.lsm_get(db, b"name", buf, 64)   # rc == LSM_OK → buf.value == b"tom"

dll.lsm_close(db)
```

返回码：`LSM_OK = 0`，`LSM_NOTFOUND = -1`，`LSM_ERROR = -2`。

## 磁盘格式（SSTable v3）

```
Header 40B = magic(8) | version(4)=3 | entry_count(4) | block_size(4)
           | block_index_offset(8) | bloom_offset(8) | padding(4)

[Block 0]   块头(min_key/max_key/num_entries/data_bytes) + 条目 + CRC-32(4)
[Block 1]   ...
[Bloom]     num_hash(4) | bitmap_bytes(4) | bitmap
[Block Idx] num_blocks(4) + (min_key, block_offset(8)) × N，按 min_key 排序
```

查询路径：Bloom 过滤 → 块索引二分（最后一个 min_key ≤ key 的块）→ 范围检查（落在块间隙直接返回 false）→ 读块验 CRC → 块内顺序扫描。

## 持久化语义

- **进程崩溃**：`put` 先写 WAL（`fflush` 推进到操作系统页缓存）再写 MemTable，进程崩溃后重启重放 WAL 即可恢复，不丢已确认数据。
- **断电**：落盘粒度 = "一次 flush"。flush 时 `SSTable::build` 内部 `fsync` 后再删 WAL，保证已刷数据安全。
- 每条 `put` 不做 `fsync` 是有意的取舍（逐条落盘会让写入吞吐掉到极低，真实数据库用 group commit 折中）；想更严格可在 `LSMTree::put` 里加 `wal_->sync()`。

## 版本历史

| 版本 | 内容 |
|---|---|
| 基础实现 | LSM 骨架：SkipList + MemTable + 基本 flush |
| v0.2 | WAL 崩溃恢复 |
| v0.3 | Compaction（合并去重、清理墓碑） |
| v0.4 | Bloom Filter |
| v0.5 | Block-based 存储格式 |
| v0.6 | Range Scan（跨表归并迭代器） |
| v0.7 | CRC-32 块校验 |
| v0.8 | fsync 落盘（先刷 SSTable 再删 WAL） |
| v1.0 | 完整实现，测试全绿 |
| v1.1 | 学习笔记追加（skip_list / memtable / sstable） |

## 学习笔记

`info/` 是 Obsidian vault，与代码一一对应的 teach-back 笔记：

- `info/skip_list.md`
- `info/memtable.md`
- `info/sstable.md`（含 quiz 与答疑记录）

## 后续计划

- 分层 Compaction（Leveled Compaction）
- Block Cache（LRU）
- 八股文 / mock 面试题 / 简历项目描述
## 学习笔记

`info/` 是 Obsidian vault，与代码一一对应的 teach-back 笔记：

- `info/skip_list.md`
- `info/memtable.md`
- `info/sstable.md`（含 quiz 与答疑记录）

## 后续计划

- 分层 Compaction（Leveled Compaction）
- Block Cache（LRU）
- 八股文 / mock 面试题 / 简历项目描述
