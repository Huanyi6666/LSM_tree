sstable结构：
┌──────────────────────────────┐
// │  Header (定长 40B)            │
// │  magic(8) | version(4)=3     │
// │  entry_count(4)               │  全部条目总数
// │  block_size(4)                │  每块目标字节数（默认 4096）
// │  block_index_offset(8)       │  块索引区起始位置
// │  bloom_offset(8)             │  Bloom Filter 起始位置 (0=无)
// │  padding(4)                  │  预留
// ├──────────────────────────────┤
// │  Block 0                     │
// │  \[min_key_len(4)]\[min_key]   │  块内最小 key
// │  \[max_key_len(4)]\[max_key]   │  块内最大 key
// │  \[num_entries(4)]            │  块内条目数
// │  \[data_bytes(4)]             │  块内 entry 数据总字节数
// │  \[entry 0]\[entry 1]...       │  key_len|key|val_len|value...
// │  \[crc32(4)]                  │  整个块的校验和
// ├──────────────────────────────┤
// │  Block 1...                  │
// ├──────────────────────────────┤
// │  Bloom Filter（可选）         │
// │  \[num_hash(4)]\[bm_bytes(4)]  │
// │  \[bitmap...]                 │
// ├──────────────────────────────┤
// │  Block Index                 │
// │  \[num_blocks(4)]             │
// │  \[min_key]\[block_offset(8B)]│  按 min_key 排序，用于二分查找
// └──────────────────────────────┘
# 数据设计
sstable拥有构造析构函数，build,get,maybe_contains函数
专门设计了Header结构包含magic,version等等hdr用的数据
一个给block hdr使用的结构BlockMeta
还有给自身使用的变量：filepath文件路径，file文件，条目数，block大小，block_index动态数组(用于二分查找)，has_bloom是否拥有布隆过滤器，bloom num 哈希函数个数，哈希比特图
iterator有一个类及其方法
# build
**传参**：目录，MemtableIterator,block_size,bloom_bits_per_key
首先用out打开文件，跳过hdr的40字节开始写条目
**写条目**：创建一个结构体pending,包含min_key,max_key,一个vector包含KV，data_bytes。一个all_key用于做bloom_filter
然后实例化结构体。
对iterator中的每个条目进行遍历：
1.计算当前条目字节开销
2.判断是否超出当前pending_block容量
2.1若超出且不为空则直接flush
**tips**:不为空的判断是防止当单个条目大小即可刷爆block导致死循环，这里保证如果当前条目会直接爆block就把它放入新block单独存储。
2.2.若没超出则加入到当前block
3.max_key更新，条目数更新，data_bytes更新，all_key追加，总条目计数++
4.iterator全遍历完成后手动flush一次
**flush**:
1.记录当前指针为offset偏移
2.把pending转入内存buf
3.对buf计算crc并且写入磁盘(这里是假写入，后续要fsync强制写入)
4.把当前block的min_key与offset存入block_index给后续idx服务
5.重置pending
# bloom_filter
包含三个参数:offset偏移量，num_hashes哈希次数，bitmap_bytes位图大小
1.计算哈希函数个数
2.计算位图大小
3.通过上一步的all_key对所有key构建位图
4.计算当前位置offset并且将三个参数全部填入文件
# block_index
1.记录当前位置填入offset
2.将之前得到的block_index逐个填入文件
# 回填header
1.将参数逐一填入结构体hdr中
2.调用参数把hdr写入
# 结束
1.关闭out
2.fsync强制刷盘
# --读取操作--
# sstable构造函数
还记得我们上述说的sstable类嘛，其中有不少成员变量，这里的构造函数之一就是读取文件并且把这些变量填好
1.读取header数据
2.验证魔数与version
3.指针位移到block_idx并且读取num_blocks
4.1.逐个读取min_key和blk_offset
4.2.根据blk_offset跑去读对应块的hdr填入blk_index
4.3重复上述过程直到读完所有block
5.跳到bloom_filter区域读取num_hashes,bitmap_bytes,bitmap
# 查询操作
1.检查文件是否打开
2.bloom_filter快速过滤
3.在块索引index二分查找(找到第一个min_key>key然后回退到其前一个块)
4.读取整个块到内存并且检查crc
5.crc正常则顺序查key
(iterator的流程和上述的34差不多就不重复说了，但是这里会跨)
# quiz

## Q1 磁盘 Block Index 为什么只存 min_key 不存 max_key？
**我的答案**：不需要。二分只需要确定 key 可能在哪一块 block，用 min_key 比较即可：
- key ≥ 当前块的 min_key → key 可能在这个块或之后的块
- key < 当前块的 min_key → 一定不在这个块
- 出现 key < min_key 时，key 一定在前一个块里或块间隙中
max_key 是构造 SSTable 时 read_block_meta 从块头读进 block_index_ 的。

## Q2 二分定位后为什么要检查 key > it->max_key 就返回 false？
**我的答案**：只有当读到最后一个 Block 时才会触发，减少 key 超出整个 sstable 的 max_key 时的查询耗时。

**点评**：✗ 错在"只有最后一个块"。任何块间隙都会触发，不只最后一个：
- Block 0：keys \[apple, banana, cherry]，max_key = cherry
- Block 1：keys \[grape, kiwi]，min_key = grape
- 查 durian：二分退到 Block 0，durian > cherry → false。这是两块之间的间隙，不是最后一块。
- 我答的"key 超出全表 max_key"只是特例（查 zebra 那种）。

这个分支的意义（接上次 get() vs seek() 的讨论）：
- get()：key 在间隙 → 文件里必然没有（key 全局唯一、只在一个块）→ 直接 false，不读盘
- seek()：target 在间隙 → 跳到下一个块，找第一个 ≥ target 的条目（sstable.cpp:833 附近）

细节：间隙里的 key 不会插入 bloom filter，开 bloom 时间隙 key 早被 bloom 挡掉，范围检查像免费的兜底；但 bloom 可关（bloom_bits_per_key=0），那时它就是唯一的间隙过滤器。

## Q3 Bloom Filter 是文件级还是块级？bitmap 大小怎么算？
**我的答案**：文件级。bitmap 大小 = bloom_bits_per_key × 条目数 total_count；total_count == 0 则不创建 bitmap。

- 文件级：整个 SSTable 只有一张 bitmap，覆盖所有 key。本项目的代码就是这个——all_keys 在 build 时收集所有块的 key（sstable.cpp:442），第二阶段统一建图（sstable.cpp:529）。它只能回答"整个文件里有没有"。
- 块级：每个 block 自己带一张小 bloom，定位到块后先查，能跳过"块内没有"的整块读取（LevelDB/RocksDB 用这种）。
- 本项目选文件级是设计选择：实现简单、图小；块级更省读盘但每块有开销。

## Q4 read_block_verify 是边读边算还是读完整块再算？为什么？
**我的答案**：边读边算，每读完一小块字节就更新一次 crc，猜测是防止缓冲区溢出。

**点评**：◐ "边读边算"对，原因错。不是防缓冲区溢出——缓冲区全是动态的（dst.resize(len)），没有固定缓冲会被撑爆；lbuf[4] 只是 4 字节中转站。
真正原因：CRC 必须覆盖整个块，而读取器本来就是逐段解析的（每段 = 4 字节长度前缀 + payload，read_and_feed）。每读一段就喂 crc32_update，就不用为了算 CRC 再组装一份完整连续的块缓冲。
对照 build：build 反而先把整块组装进 buf（sstable.cpp:459），因为写盘本身需要连续字节流；读是解析进各自独立对象，流式喂 CRC 省一次整块拷贝。

## Q5 1MB 的 value 远大于 block_size，build 会发生什么？
**我的答案**：build 会先把当前 block flush，然后在新的 block 中填入 value 再 flush，因为有空块直接写入的操作，防止死循环。
