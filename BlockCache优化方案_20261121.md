# Block Cache 优化评估与方案（2026-11-21）

> 对象：当前 `engine/src/block_cache.cpp`、`engine/src/sstable.cpp`、`engine/src/lsm_tree.cpp`
> 范围：只讨论 Block Cache / SSTable CRC 路径；暂不修改源码。

## 0. 结论先行

你的两个判断**部分成立，但需要修正量级和根因**：

1. `invalidate_file` 确实有重复全 cache 扫描和临时 `keep` 数组分配；
   单次调用是 **O(C)**，而 `compact()` 对 F 个旧文件逐个调用，总成本是
   **O(F × C)**（C = cache 条目数，F = 旧 SSTable 数）。它不是单次 O(C×F)，
   但“多文件 compact 时会反复扫描整个 cache”这个判断成立。
2. 当前 SSTable 构造时确实不校验数据块；但 `get()` 不是无条件“每次”校验：
   - cache hit：不校验；
   - cache miss：校验一个 block；
   - cache off：每个读到的 block 都校验；
   - scan/compaction 的 Iterator：每个块都校验。

   更重要的是：**`read_block_verify()` 没有额外复制 `entries_buf`**。
   `entries_buf` 是直接读入的，之后 `std::move` 进 cache；真正的大量拷贝在
   `read_string_buf()` / `find_in_block_entries()` 里，每个 key/value 都通过
   `std::string` / `substr` 复制。仅加一个 4B 的 SSTable 级 flag 不会消掉这些
   拷贝，也不能安全地表示“部分块已校验”。

## 1. 现有实现的事实核对

### 1.1 `invalidate_file`

当前代码（`engine/src/block_cache.cpp:113` 起）：

```cpp
std::vector<Entry*> keep;
keep.reserve(clock_.size());
for (Entry* entry : clock_) {
    if (entry->key.filepath == filepath) {
        Key key = entry->key;
        resident_bytes_ -= entry->block.charge;
        entries_.erase(key);
        ++stats_.invalidations;
    } else {
        keep.push_back(entry);
    }
}
clock_.swap(keep);
hand_ = 0;
```

实际复杂度：

- 扫描 `clock_`：O(C)
- 非失效条目做一次指针 `push_back`：O(C)
- 失效条目 `entries_.erase(key)`：unordered_map 平均 O(1)
- `Key key = entry->key`：每个失效条目复制一次 filepath 字符串
- `clock_.swap`：O(1)
- 临时 `keep` 分配：每次调用一次 O(C) 指针数组

**没有复制整个 `Block`/`entries` 数据区**；`keep` 里是 `Entry*`，不是 `Entry`。
但是 `compact()` 在 `engine/src/lsm_tree.cpp:589` 左右对每个旧文件调用一次：

```cpp
for (const auto& p : old_paths) {
    block_cache_->invalidate_file(p);
}
```

因此多文件 compact 的总成本约为 O(F×C)，并且会做 F 次 O(C) 临时数组分配。
这个结构确实值得优化，尤其是 W3 这种几十个文件的场景。

### 1.2 CRC 与 `entries_buf`

构造 `SSTable` 时读取：

- Header
- Block Index（只读块的 min/max/num/data_bytes）
- Bloom Filter

**不读取数据块，也不校验块 CRC**。这一点你的判断成立。

`SSTable::get()`（`engine/src/sstable.cpp:727`）：

- cache hit：直接从缓存 block 扫描，不读文件、不算 CRC；
- cache miss：调用 `read_block_verify()`，读入一个 block 并校验；
- cache off：每次 block 读取都校验。

`SSTable::Iterator::seek_to_block_entries()`（`sstable.cpp:843` 左右）：

- scan、compaction 走 Iterator；
- 每个块读取都会调用 `read_block_verify()`；
- 当前没有 block cache 参与。

`read_block_verify()`（`sstable.cpp:335`）内部：

```cpp
entries_buf.resize(data_bytes);
in.read(&entries_buf[0], data_bytes);
crc = crc32_update(crc, entries_buf.data(), data_bytes);
```

这里是**直接读入 + 增量 CRC**，没有为 CRC 再复制一份 block。cache miss 后：

```cpp
block.entries = std::move(entries_buf);
```

也是 move，不是 copy。

真正的字符串拷贝在：

- `read_string_buf()`（`sstable.cpp:232`）：`buf.substr(pos, len)`
- `find_in_block_entries()`（`sstable.cpp:241`）：每个候选 key/value 都构造
  `std::string cur_key` / `std::string cur_val`

所以“CRC 涉及大量 `entries_buf` 复制构造”这个因果判断**不准确**。当前
block cache 命中时仍会为每个 key/value 做 `substr` 和 string 构造；这是独立
于 CRC 的优化点。

### 1.3 单个 int flag 能做什么

一个 SSTable 级 `int crc_status` 只有在以下条件下才成立：

```text
构造/打开时扫描所有 block，全部 CRC 通过后 status=1
```

如果只是第一次 `get()` 校验一个 block 就把整个表标成 `1`，会误把未检查的块
当成已通过，破坏数据完整性。

因此有三条不同路线：

| 方案 | 启动成本 | 后续 get | 后续 scan/compact | 风险 |
|---|---|---|---|---|
| 保持当前：按需校验 | 低 | cache miss 校验 | 每块校验 | 最严格 |
| 每块 verified 位图 | 首次访问该块时校验 | 已验证块跳过 CRC | 已验证块跳过 CRC | 文件变化后不再检测 |
| 打开时全表校验 | 读完整 SSTable | 可跳过 CRC | 可跳过 CRC | 启动慢；后续外部损坏不再检测 |

单表一个 `int` 只适合第三种“打开时全表校验”，不适合第一种/第二种的增量
校验。若采用第二种，应使用 `std::vector<uint8_t>` 或 bitset，每个 block 一个
状态位，而不是每表一个 int。

另外，即使 CRC 被跳过，get 仍需要：

- 定位 block；
- 读入 block（除非 cache 命中）；
- 解析 entries；
- 复制匹配的 value。

所以 CRC flag 不会自动解决 `entries_buf` 的读取或字符串拷贝。

## 2. 优化方案

### P0：把多文件失效变成一次扫描（低风险，先做）

新增接口：

```cpp
void invalidate_files(const std::vector<std::string>& filepaths);
```

实现用 `unordered_set<std::string>` 判断旧文件，只扫描 `clock_` 一次，构造一次
`keep`：

```text
O(C + F) 次 path 比较 + O(C) 指针复制 + O(R) 次 map erase
```

`LSMTree::compact()` 改为调用一次 `invalidate_files(old_paths)`，不再对每个
文件重复遍历整个 cache。

这里要区分两层哈希：

- `unordered_set<string>` 把 old_paths 变成 O(1) 平均查询的“失效文件集合”；
- 仍然要扫描一次 `clock_`，对每个 entry 做一次 filepath 判断；
- 只有命中旧文件时才执行 `entries_.erase(key)`，这个 erase 才是平均 O(1)。

所以总成本是：

```text
O(C + F + R)
```

其中 C 是 cache 总条目数，F 是旧文件数，R 是真正失效的条目数；**不是 O(1)**。
它消除的是 F 次重复的全 cache 扫描，把 O(F×C) 降为一次 O(C) 扫描。

如果要求连 C 的扫描也避免，才需要 P1 的 per-file index：

```text
unordered_map<string, list<Entry*>> file_entries_;
```

这样 `invalidate_file(file)` 可以只访问该文件的条目，总成本约
O(F + R)；代价是每个文件维护一个链表、每个 entry 多一组链表指针。

这解决：

- F 次 O(C) 扫描；
- F 次 O(C) 临时数组分配；
- 降低几十个旧文件 compact 时的无效开销。

它仍然保留一次 O(C) 扫描，但不会再随旧文件数目放大。

### P1：按文件索引 + 链表 Clock（只有 P0 不够时再做）

如果 profiling 证明失效仍然占据 compact 的显著比例，再引入：

- `std::list<Entry*> clock_` 或带 prev/next 的侵入式链表；
- `unordered_map<std::string, std::list<Entry*>> file_entries_`。

这样：

- 从 Clock 删除一个 entry 是 O(1)；
- `invalidate_file(file)` 只遍历该文件拥有的 entries；
- 总成本 O(该文件的 cache entries)，与全局 C 无关。

代价：

- 每个 entry 多一个链表节点/前驱后继指针；
- 额外的 per-file index；
- 实现和测试复杂度上升。

建议不要一开始就上 P1；先用 P0 测量，避免为小数据集过度设计。

### P2：CRC 策略（需要先定语义）

推荐把 CRC 策略做成明确的可选策略，而不是直接用单个 int：

先明确事实：当前 CRC 是 **每个 block 一个 checksum**，不是整个 SSTable 一个
checksum。BlockCache 只缓存已经通过 block CRC 的块，因此：

- cache hit：这个 block 已验证，不需要再校验；
- cache miss：重新读块并校验该块；
- cache eviction 后重新读：重新校验该块；
- scan/compaction 走 Iterator，不走 BlockCache，每块读取都校验。

因此**不需要给 SSTable 加一个表级 `crc_status`**。表级 `int` 既不能表示
“部分 block 已验证”，也不能替代每个 block 自己的 CRC。如果确实要跨 cache
淘汰保留验证状态，应使用每块 verified 位图；但这是额外的完整性策略，不是
BlockCache 正确性的必要条件。

#### 选项 A：严格校验（默认）

保持当前行为：

- cache miss / iterator 每块校验；
- cache hit 不校验（因为缓存块插入前已验证）；
- 外部文件被修改后，未命中读取仍会报错。

只做 P0 + 字符串解析优化。这是最安全、最容易解释的方案。

#### 选项 B：每块 verified 位图（推荐的性能折中）

在 SSTable 增加：

```cpp
std::vector<uint8_t> block_crc_verified_; // 1B/block，或 bitset
```

第一次 `read_block_verify()` 成功后置位；后续同一块读取跳过 CRC。

- 每个 block 独立，不会把未验证块误标为已验证；
- 不要求启动时扫描全表；
- 仍需在文档中说明：文件在首次验证后被外部篡改时不会再检测。

如果 scan/compaction 是主要热点，这个方案比全表 int flag 更合理。

#### 选项 C：打开时全表校验（你的 4B int 方案）

增加一次性 `verify_all_blocks()`：

```text
for each block: read_block_verify()
全部成功 -> fully_verified_ = true
```

`fully_verified_` 可以用 `bool`/int 表示；只有全表扫描完成后才允许跳过后续
CRC。它省掉后续 CRC，但把成本前移到打开/首次使用，并且如果之后文件被外部
修改，将不再检测。

这个方案适合“文件不可变且打开后不担心外部损坏”的场景；不适合把 CRC 当作
每次读取的完整性保证。

### P3：减少 `entries_buf` 字符串拷贝

这部分与 CRC 独立，建议后续单独做：

- `read_string_buf()` 增加返回 `std::string_view` 的内部版本；
- `find_in_block_entries()` 用 view 比较 key；
- 只有 key 命中时才 `value.assign(view.data(), view.size())`；
- 不再为每个未命中的候选 key/value 构造 `std::string`。

预期收益：

- 大 value、宽 block、重复 miss 场景减少堆分配；
- 不改变 block 格式；
- 需要保证 view 生命周期不超过 `entries_buf`/cache block。

## 3. 验证与验收

### 3.1 功能测试

1. `compact()` 多文件后旧缓存全部失效；
2. `invalidate_files` 不影响其他文件缓存；
3. cache hit / miss / eviction / disabled 全部仍正确；
4. cache 规避路径不会绕过 CRC（首次读取损坏块仍抛异常）；
5. 采用 verified 位图/全表校验时，明确测试“验证后损坏”的策略边界。

### 3.2 性能测试

1. **饱和 cache + 多文件 compact**：42 个文件、64MB cache，比较当前与 P0；
2. **1M 数据 cache on/off**：记录 p50/p90/p99、命中率、淘汰次数；
3. **scan/compaction**：记录每块 CRC 次数（增加调试计数）；
4. **启动成本**：如果做全表校验，记录 open 时间与后续 get/scan 时间；
5. **字符串拷贝**：比较 P3 前后的分配次数/吞吐，避免只看整体时间。

### 3.3 建议的最终顺序

1. 先做 P0 `invalidate_files` 单次扫描；
2. 用饱和 cache + 42 文件 compact 量化是否还需要 P1；
3. 如果选择性能优先，做 P2 的每块 verified 位图；
4. 如果坚持“打开时校验”，单独做 P2-C，并明确启动成本与损坏检测边界；
5. 最后做 P3 的 string_view，减少 `entries_buf` 之后的解析拷贝。

## 4. 不建议的做法

- 不要在一次 block 校验成功后设置整表 `crc_status=1`；
- 不要把“跳过一次 CRC”误认为“消除了 entries_buf 的读取/解析”；
- 不要为了省 CRC 而删除缓存命中前的完整性保障，除非明确接受新的语义；
- 不要在没有基准的情况下先引入 per-file index + 侵入式链表。

## 5. 需要你确认的决策

最关键的选择是 CRC 语义：

1. **严格校验（推荐先保持）**：每次 cache miss / iterator 读取都校验；
2. **每块 verified 位图**：第一次校验后该块跳过 CRC，后续文件外部损坏不检测；
3. **打开时全表校验**：用一个表级 bool/int 跳过后续 CRC，启动成本前移。

确认选择后，P0 的失效优化无论哪种方案都可以独立先做。

## 6. 当前实现状态（2026-11-29）

- [x] `invalidate_files(old_paths)` 已实现为一次 cache 扫描 + old-path 哈希集合；
  `compact()` 已改为一次批量调用；
- [x] `find_in_block_entries()` 已改用 `std::string_view`，未命中的 key/value
  不再构造 `std::string`，只有命中时复制 value；
- [ ] `SSTable::Iterator` 仍使用 `read_string_buf()` 返回 `std::string`，
  因为 Iterator 的公开 `key()/value()` 仍返回字符串；这是下一步可选优化；
- [ ] SSTable 级 CRC 状态没有加入，保持每 block CRC；
- [x] 全部 10 个测试通过，新增批量失效测试通过；
- [x] bench 与 DLL 已重新编译，cache on/off smoke 测试通过。

## 7. `invalidate_file` vs `invalidate_files` 微基准

为了验证批量失效的实际收益，做了一个和 LSM 结构近似的合成基准：

- 42 个旧 SSTable 路径；
- 每个文件 1,200 个缓存 block，共 50,400 个 entry；
- 每个 block 的 entries 数据区 4KB；
- 同一 cache 内容、同一机器、5 轮中位数；
- 不计填 cache 的时间，只计失效调用本身。

| 调用方式 | 中位数 |
|---|---:|
| 循环 42 次 `invalidate_file` | 37.01ms |
| 一次 `invalidate_files(old_paths)` | 30.66ms |
| 提升 | **1.21×** |

结论：

- 批量接口确实消除了 F 次全 cache 扫描，方向正确；
- 但这个合成场景下只快约 21%，因为最终都要删除约 50k 个 entry，
  `unordered_map::erase` 和 block 字符串析构占了主要时间；
- 实际 compact 的 merge、build、fsync 也可能占大头，因此不能把 1.21×
  外推成整体 compact 的 1.21×；
- 如果后续真实 profile 仍显示失效是热点，再考虑 per-file index + 链表
  Clock；目前不建议为了这个微基准直接增加索引复杂度。
