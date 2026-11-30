# Block Cache（读侧块缓存）

## 为什么需要它

SSTable 是不可变文件。一次命中点查在缓存未命中时通常要做：

```text
Bloom 过滤 → 块索引二分 → 范围检查 → seekg/read → CRC-32 → 块内解码
```

这些步骤里，Bloom 和块索引都在内存中，真正重复的 I/O 和解析成本集中在
“读一个 block、校验、逐条解析”。Block Cache 把已经校验过的 block 留下来，
下一次查同一个块时直接从内存扫描。

它不是 InnoDB 的 buffer pool：SSTable 不会原地更新，缓存块不会变脏，所以
不需要 dirty page、回写和 WAL 保护。写路径仍由 WAL + MemTable 负责。

## 缓存什么

缓存 key 是：

```text
(SSTable filepath, block offset)
```

缓存 value 是：

```text
min_key + max_key + num_entries + data_bytes + entries 数据区
```

只有 `read_block_verify()` 验证 CRC 成功的块才允许插入缓存。缓存命中时不再
重复访问文件；如果缓存被清空，下一次读取仍会走原来的 CRC 校验路径。

## Clock 淘汰

每个条目有一个 `referenced` 位：

1. `find()` 命中时把该位置 1；
2. 容量超限时从 clock hand 开始扫描；
3. referenced=1 的条目只清位并前进，第二次经过仍未引用就淘汰；
4. 淘汰时从 map 删除条目，并扣掉 `charge`。

`charge` 估算为 `Block` 对象 + 三个字符串的 `capacity()`。单线程实现不需要
锁，也不需要为引用计数加原子操作。

## 哪些路径不走缓存

第一版只让 `SSTable::get()` 使用缓存：

- `SSTable::Iterator`（范围扫描）不走缓存；
- compaction 的 K 路归并走 Iterator，也不走缓存；
- 这样顺序扫描不会把热点块全部冲掉，cache 的容量留给点查。

compaction 删除旧文件前会调用 `invalidate_file(filepath)`，防止缓存继续引用
已经不存在的 SSTable。

## 统计字段

`LSMTree::block_cache_stats()` 返回：

- `hits` / `misses`：点查块缓存命中与未命中；
- `evictions`：Clock 淘汰次数；
- `inserts`：插入/更新次数；
- `bypasses`：容量为 0、或单块大于整个 cache 的旁路次数；
- `invalidations`：因 compaction 失效的文件条目数；
- `resident_bytes` / `capacity_bytes`：当前占用与容量。

## 测试覆盖

`engine/tests/test_block_cache.cpp` 覆盖：

- 第一次读 miss、第二次读 hit；
- 小容量强制淘汰且结果仍正确；
- capacity=0 完全旁路；
- 文件失效后重新从磁盘读；
- LSMTree flush / compact 后缓存路径不影响正确性。

## 取舍

- 缓存太小会频繁淘汰；缓存太大则挤占进程内存。默认 64MB，可通过
  `LSMTree` 构造函数的第三个参数或 bench 的 `--cache-bytes` 调整。
- 当前先缓存“已验证的原始 entries 数据区”，没有把 entry 解析成独立对象；
  这样实现简单，命中时仍有块内顺序扫描，但省掉了文件 I/O 和 CRC。
- 在 11.9MB 小数据集上，系统页缓存已经能缓存文件；Block Cache 的收益主要
  来自省掉 seek/read/CRC/解码，而不是省磁盘寻道。

## 本轮实测（2026-11-08）

### 100k 条 / 5 个 SSTable

| 配置 | 吞吐 | p50 | p99 | cache 统计 |
|---|---:|---:|---:|---|
| cache off | 46–47k ops/s | 20.3–20.6µs | 32–35µs | 0 |
| cache 64MB | 368–427k ops/s | 1.7µs | 21.9–23.2µs | hits 97,141 / misses 2,859 / resident 12.0MB |

小数据集能完全装进 64MB cache，重复查询主要省掉块读取、CRC 和块内解码。

### 1M 条 / 42 个 SSTable / 118.85MB

| 配置 | 吞吐 | p50 | p90 | p99 | cache 统计 |
|---|---:|---:|---:|---:|---|
| cache off | 42.1k ops/s | 22.6µs | 28.3µs | 39.2µs | 0 |
| cache 64MB | 66.5k ops/s | 5.9µs | 29.0µs | 41.3µs | hits 543,620 / misses 456,380 / evictions 440,406 |
| cache 128MB | 207.0k ops/s | 3.8µs | 6.1µs | 24.8µs | 无淘汰，resident 120.1MB |
| cache 256MB | 229.4k ops/s | 3.5µs | 5.1µs | 24.6µs | 无淘汰，resident 120.1MB |

64MB 在 42 文件时会发生大量淘汰，p50 仍下降但 p90/p99 不够稳定；容量能装下
所有热块后，p50 进一步降到约 3.5–3.8µs。这说明 **cache 容量必须和真实
工作集一起调**，不能把“开了 cache”当成无条件收益。
