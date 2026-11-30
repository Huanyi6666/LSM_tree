// SSTable 实现 — 这里你会学到 C++ 文件 I/O 的核心操作
#include "sstable.h"
#include "block_cache.h"

#include <algorithm>
#include <cstring>   // memcpy
#include <iostream>
#include <memory>
#include <string_view>

#ifdef _WIN32
#include <io.h>       // _commit, _fileno (Windows)
#else
#include <unistd.h>   // fsync, fileno (POSIX)
#endif

namespace lsm {

// ============================================================================
// 工具函数：读写整数（小端序，跨平台安全）
// ============================================================================

// 【知识点】为什么不用 fstream 直接 >> 或 write(&int, 4)？
// 因为不同 CPU 的字节序可能不同（x86 是小端，网络是大端）。
// 这里统一用小端序（least significant byte first）写入，读取时也按小端解码。
// 另外 write(&int, 4) 在 int 不是 4 字节的平台上也会有麻烦。
//这里指出一下实现逻辑：对一个值1234，无论是小端序还是大端序，其传入的val都是相同的
//但是其在内存中的储存逻辑不同，前者1234后者4321，对进行位运算后可以保证统一小端序保存到内存中
static void write_uint32(std::ofstream& out, uint32_t val) {
    uint8_t buf[4];
    buf[0] = val & 0xFF;
    buf[1] = (val >> 8) & 0xFF;
    buf[2] = (val >> 16) & 0xFF;
    buf[3] = (val >> 24) & 0xFF;
    out.write(reinterpret_cast<const char*>(buf), 4);
}

static uint32_t read_uint32(std::ifstream& in) {
    uint8_t buf[4];
    in.read(reinterpret_cast<char*>(buf), 4);
    return buf[0] | (buf[1] << 8) | (buf[2] << 16) | (buf[3] << 24);
}
//上下两个的区别就是前者int32后者int64，1个8byte一个4byte
static void write_uint64(std::ofstream& out, uint64_t val) {
    uint8_t buf[8];
    for (int i = 0; i < 8; ++i) {
        buf[i] = (val >> (i * 8)) & 0xFF;
    }
    out.write(reinterpret_cast<const char*>(buf), 8);
}

static uint64_t read_uint64(std::ifstream& in) {
    uint8_t buf[8];
    in.read(reinterpret_cast<char*>(buf), 8);
    uint64_t val = 0;
    for (int i = 0; i < 8; ++i) {
        val |= static_cast<uint64_t>(buf[i]) << (i * 8);
    }
    return val;
}

// 【知识点】写入变长字符串 = 先写长度（4 字节），再写数据
// 这是最常见最简单的二进制序列化格式（也叫 length-prefixed string）
static void write_string(std::ofstream& out, const std::string& s) {
    //写当前数据的字节数
    write_uint32(out, static_cast<uint32_t>(s.size()));
    //写当前数据
    out.write(s.data(), s.size());
}

static std::string read_string(std::ifstream& in) {
    uint32_t len = read_uint32(in);
    std::string s(len, '\0');
    in.read(&s[0], len);
    return s;
}

// ============================================================================
// Bloom Filter 工具
// ============================================================================

// FNV-1a 64-bit hash（与 std::hash 搭配做双哈希）
// FNV: Fowler–Noll–Vo，简单且分布均匀的非加密哈希
//手动哈希
static uint64_t fnv1a_64(const std::string& s) {
    uint64_t hash = 14695981039346656037ULL;   // FNV offset basis
    for (char c : s) {
        hash ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
        hash *= 1099511628211ULL;               // FNV prime
    }
    return hash;
}

// 计算最优哈希函数数量：k = (bits_per_key) * ln(2)
static uint32_t optimal_num_hashes(int bits_per_key) {
    if (bits_per_key <= 0) return 0;
    // ln(2) ≈ 0.693, bits_per_key * 0.693 ≈ bits_per_key * 693 / 1000
    uint32_t k = static_cast<uint32_t>(bits_per_key * 0.693 + 0.5);
    return k < 1 ? 1 : k;
}

// 在位图中设置第 pos 位(pos是比特位)
static void bloom_set_bit(std::vector<uint8_t>& bitmap, uint64_t pos) {
    //在bitmap中pos/8即对应字节位，对0000 0001逻辑左移pos%8位对应比特位
    bitmap[pos / 8] |= (1U << (pos % 8));
}

// 在位图中读取第 pos 位
static bool bloom_get_bit(const std::vector<uint8_t>& bitmap, uint64_t pos) {
    return (bitmap[pos / 8] & (1U << (pos % 8))) != 0;
}

// 对 key 做 k 次哈希，调用 callback(pos) 对每个位置
template<typename Func>
static void bloom_hash(const std::string& key, uint32_t num_hashes, uint64_t bitmap_bits, Func callback) {
    uint64_t h1 = std::hash<std::string>{}(key);//std函数的哈希
    uint64_t h2 = fnv1a_64(key);//手动做的哈希
    // 双哈希: pos_i = (h1 + i * h2) % bitmap_bits(若h2%bits==0会导致只有一个bit标记位，大幅提升假阳性)
    for (uint32_t i = 0; i < num_hashes; ++i) {
        uint64_t pos = (h1 + i * h2) % bitmap_bits;//h1+ih2做双哈希
        //这里用callback可以省略调用，bloomhash可以用于设置位图，也可以用于检查位图(bloomfilter过滤)
        //所以用callback可以直接为两个功能服务而不是单独的设置/检查
        callback(pos);
    }
}
//下面两个函数实际上是对bloom_hash的细分，一个用于插入一个用于检查

// 将一个 key 插入 Bloom Filter
static void bloom_insert(const std::string& key, uint32_t num_hashes,
                          std::vector<uint8_t>& bitmap) {
    uint64_t bits = static_cast<uint64_t>(bitmap.size()) * 8;
    bloom_hash(key, num_hashes, bits, [&](uint64_t pos) {
        bloom_set_bit(bitmap, pos);
    });
}

// 检查 key 是否可能存在
static bool bloom_check(const std::string& key, uint32_t num_hashes,
                         const std::vector<uint8_t>& bitmap) {
    uint64_t bits = static_cast<uint64_t>(bitmap.size()) * 8;
    bool found = true;
    //逐位检查是否为1
    bloom_hash(key, num_hashes, bits, [&](uint64_t pos) {
        if (!bloom_get_bit(bitmap, pos)) found = false;
    });
    return found;
}

// ============================================================================
// CRC-32 校验和（IEEE 802.3 标准）
//
// 【为什么用 CRC-32？】
// 磁盘可能发生"静默损坏"——位翻转、坏扇区等，文件读起来"正常"但数据是错的。
// 给每个块附加一个校验和，读取时重新计算并比对，不匹配 = 数据已损坏。
//
// 【原理】
// CRC = Cyclic Redundancy Check（循环冗余校验）。
// 把数据看成一个大数，除以一个固定的"生成多项式"，余数就是校验和。
// 实现上常用"查表法"：预先算好 256 个多项式余数，每字节一次查表，速度快。
// 这里用的是标准多项式 0xEDB88320（reflected 形式）。
//
// 【标准测试向量】
// crc32("123456789") == 0xCBF43926，这是全世界统一的校准值。
// ============================================================================

// 生成/返回 256 项 CRC 查找表（首次调用时初始化一次）
static const uint32_t* crc32_table() {
    static uint32_t table[256];
    //这里不用static会导致每次求crc都重新初始化一次
    static bool initialized = false;
    if (!initialized) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int j = 0; j < 8; ++j) {
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        initialized = true;
    }
    return table;
}

// 增量更新 CRC（可分段喂入数据），调用者负责初始值和最终异或
static uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    const uint32_t* table = crc32_table();
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc;
}

// 完整计算一段数据的 CRC-32
uint32_t crc32_checksum(const void* data, size_t len) {
    uint32_t crc = crc32_update(0xFFFFFFFFu,
                                static_cast<const uint8_t*>(data), len);
    return crc ^ 0xFFFFFFFFu;
}

// ============================================================================
// 内存缓冲序列化 — 把数据写到内存，最后再统一写进磁盘
//
// 【为什么要缓冲？】
// 1. 块尾的 CRC 需要覆盖"整个块的内容"，必须先算完才能写
// 2. 减少文件io，加快读写
// 3. 与读取侧的"读块到内存再扫描"对称，读写模型一致
// ============================================================================
//把数据写到内存
static void write_uint32(std::string& out, uint32_t val) {
    uint8_t buf[4];
    buf[0] = val & 0xFF;
    buf[1] = (val >> 8) & 0xFF;
    buf[2] = (val >> 16) & 0xFF;
    buf[3] = (val >> 24) & 0xFF;
    out.append(reinterpret_cast<const char*>(buf), 4);
}

static void write_string(std::string& out, const std::string& s) {
    write_uint32(out, static_cast<uint32_t>(s.size()));
    out.append(s.data(), s.size());
}

// 从内存缓冲中解析（get 和 Iterator 在块加载到内存后使用）
static uint32_t read_uint32_buf(const std::string& buf, size_t& pos) {
    uint32_t v = static_cast<uint8_t>(buf[pos])
               | (static_cast<uint8_t>(buf[pos + 1]) << 8)
               | (static_cast<uint8_t>(buf[pos + 2]) << 16)
               | (static_cast<uint8_t>(buf[pos + 3]) << 24);
    pos += 4;
    return v;
}

static std::string read_string_buf(const std::string& buf, size_t& pos) {
    uint32_t len = read_uint32_buf(buf, pos);
    std::string s = buf.substr(pos, len);
    pos += len;
    return s;
}

// 只读视图版本：std::string_view会直接把buf中的string引用，而不需要用string造成不必要的内存浪费
// find_in_block_entries 只做 key 比较，不需要为每个候选条目分配字符串。
static std::string_view read_string_view(const std::string& buf, size_t& pos) {
    uint32_t len = read_uint32_buf(buf, pos);
    const char* data = buf.data() + pos;
    pos += len;
    return std::string_view(data, len);
}

// 在已经解析好的 block entries 数据区中查找 key。
// 缓存命中和磁盘读入后的扫描共用这段逻辑，避免两条路径行为分叉。
static bool find_in_block_entries(const std::string& entries_buf,
                                  uint32_t num_entries,
                                  const std::string& key,
                                  std::string& value) {
    const std::string_view key_view(key);//把key做成view便于同类型比较
    size_t pos = 0;
    for (uint32_t i = 0; i < num_entries; ++i) {
        const std::string_view cur_key = read_string_view(entries_buf, pos);
        const std::string_view cur_val = read_string_view(entries_buf, pos);
        if (cur_key == key_view) {
            // 只有命中时才把 value 复制到调用者缓冲区。
            value.assign(cur_val.data(), cur_val.size());
            return true;
        }
        if (cur_key > key_view) {
            break;
        }
    }
    return false;
}

// ============================================================================
// Header 读写
// ============================================================================
void SSTable::write_header(std::ofstream& out, const SSTable::Header& hdr) {
    //根据传参hdr写入header
    write_uint64(out, hdr.magic);
    write_uint32(out, hdr.version);
    write_uint32(out, hdr.entry_count);
    write_uint32(out, hdr.block_size);
    // 偏移量字段统一走 write_uint64（显式小端），和 magic 等字段保持一致
    write_uint64(out, hdr.block_index_offset);
    write_uint64(out, hdr.bloom_offset);
    write_uint32(out, hdr.padding);   // 预留 4 字节
}

SSTable::Header SSTable::read_header(std::ifstream& in) {
    Header hdr;
    hdr.magic       = read_uint64(in);
    hdr.version     = read_uint32(in);
    hdr.entry_count = read_uint32(in);
    hdr.block_size  = read_uint32(in);
    hdr.block_index_offset = read_uint64(in);
    hdr.bloom_offset       = read_uint64(in);
    hdr.padding            = read_uint32(in);   // 跳过预留字节
    return hdr;
}

// ============================================================================
// 条目读写
// ============================================================================
void SSTable::write_entry(std::ofstream& out,
                          const std::string& key,
                          const std::string& value) {
    //传入kv和指定处书写条目
    write_string(out, key);
    write_string(out, value);
}

bool SSTable::read_entry(std::ifstream& in,
                         std::string& key,
                         std::string& value) {
    if (in.eof() || in.peek() == EOF) {
        //若指针读到末尾
        return false;
    }
    //反之说明读到了
    key   = read_string(in);
    value = read_string(in);
    return !in.fail();//这里的返回不是单纯返回true是为了防止读取过程出现错误
}

// ============================================================================
// 块元数据读写 — 从给定 offset 读取一个 Block 的头部信息
// ============================================================================
SSTable::BlockMeta SSTable::read_block_meta(std::ifstream& in, uint64_t offset) {
    BlockMeta meta;
    meta.offset = offset;
    in.seekg(offset);

    meta.min_key     = read_string(in);  // [min_key_len][min_key_data]
    meta.max_key     = read_string(in);  // [max_key_len][max_key_data]
    meta.num_entries = read_uint32(in);
    meta.data_bytes  = read_uint32(in);
    return meta;
}

// ============================================================================
// 读取一个完整的块到内存并校验 CRC
//
// 【返回值】true = 校验通过；false = 读取失败或 CRC 不匹配（数据损坏）
// 【输出】解析出的块头字段 + 条目数据区（不包含块尾的 CRC 字段）
//
// 边读边算 CRC：把块头（min_key/max_key/num/data_bytes）和条目数据
// 的原始字节逐段喂给 crc32_update，最后和块尾存储的 CRC 比对。
// ============================================================================
static bool read_block_verify(std::ifstream& in, uint64_t offset,
                              std::string& min_key, std::string& max_key,
                              uint32_t& num_entries, uint32_t& data_bytes,
                              std::string& entries_buf) {
    in.clear();
    in.seekg(offset);
    if (!in) return false;

    uint32_t crc = 0xFFFFFFFFu;   // CRC 初始值
    uint8_t  lbuf[4];

    // 读 4 字节长度前缀并喂给 CRC
    auto read_and_feed = [&](std::string& dst) -> bool {
        if (!in.read(reinterpret_cast<char*>(lbuf), 4)) return false;
        crc = crc32_update(crc, lbuf, 4);
        uint32_t len = lbuf[0] | (lbuf[1] << 8) | (lbuf[2] << 16) | (lbuf[3] << 24);
        dst.resize(len);
        if (len > 0) {
            if (!in.read(&dst[0], len)) return false;
            crc = crc32_update(crc,
                reinterpret_cast<const uint8_t*>(dst.data()), len);
        }
        return true;
    };

    // ---- 块头：min_key / max_key / num_entries / data_bytes ----
    //这里加crc的原因是crc是涵括整个block的，所以要从minkey开始计算crc一直往后算，边读边算
    if (!read_and_feed(min_key)) return false;
    if (!read_and_feed(max_key)) return false;

    if (!in.read(reinterpret_cast<char*>(lbuf), 4)) return false;
    crc = crc32_update(crc, lbuf, 4);
    num_entries = lbuf[0] | (lbuf[1] << 8) | (lbuf[2] << 16) | (lbuf[3] << 24);

    if (!in.read(reinterpret_cast<char*>(lbuf), 4)) return false;
    crc = crc32_update(crc, lbuf, 4);
    data_bytes = lbuf[0] | (lbuf[1] << 8) | (lbuf[2] << 16) | (lbuf[3] << 24);

    // ---- 条目数据区 ----
    entries_buf.resize(data_bytes);
    if (data_bytes > 0) {
        if (!in.read(&entries_buf[0], data_bytes)) return false;
        crc = crc32_update(crc,
            reinterpret_cast<const uint8_t*>(entries_buf.data()), data_bytes);
    }

    // ---- 块尾存储的 CRC ----
    if (!in.read(reinterpret_cast<char*>(lbuf), 4)) return false;
    uint32_t stored_crc = lbuf[0] | (lbuf[1] << 8) | (lbuf[2] << 16) | (lbuf[3] << 24);

    crc ^= 0xFFFFFFFFu;   // CRC 最终异或

    return crc == stored_crc;
}

// ============================================================================
// fsync 工具 — 把文件数据强制刷到物理磁盘
//
// 【为什么要重新打开文件？】
// 构建时用的 std::ofstream 不暴露底层文件描述符（fd），
// 而 fsync 必须要 fd，所以写完关闭后用 C 的 fopen 重新打开再同步。
//
// 【为什么在 build 里就要 fsync？】
// 这是"先刷 SSTable、再删 WAL"持久化顺序的关键一步：
// 只有 SSTable 真正落盘了，WAL 里的旧数据才算安全转移完成，
// 此时删掉 WAL 才不会造成数据丢失。
// ============================================================================
static void fsync_file(const std::string& path) {
    // "r+b" = 可读可写，不创建、不截断（文件刚写完，一定存在）
    std::FILE* fp = std::fopen(path.c_str(), "r+b");
    if (!fp) {
        throw std::runtime_error("Cannot reopen file for fsync: " + path);
    }

    // 【知识点】系统调用必须检查返回值
    // fsync/_commit 失败 = 数据并没有真正落盘，
    // 但我们却以为它落盘了 → 之后删除 WAL 就会造成数据丢失。
    // 所以宁可抛异常中断 flush，也不能静默假装成功。
    // （与 CRC 校验同一哲学：出错就报，绝不返回"看起来对"的数据）
#ifdef _WIN32
    if (_commit(_fileno(fp)) != 0) {
        std::fclose(fp);
        throw std::runtime_error("fsync (_commit) failed: " + path);
    }
#else
    if (fsync(fileno(fp)) != 0) {
        std::fclose(fp);
        throw std::runtime_error("fsync failed: " + path);
    }
#endif
    std::fclose(fp);
}

// ============================================================================
// 核心：构建 SSTable
// ============================================================================
SSTable SSTable::build(const std::string& filepath,
                       MemTableIterator& it,
                       uint32_t block_size,
                       int bloom_bits_per_key) {
    // 【知识点】std::ofstream — 输出文件流
    // std::ios::binary 阻止文本模式转换（如 Windows 上 \n → \r\n）
    std::ofstream out(filepath, std::ios::binary);
    if (!out.is_open()) {
        throw std::runtime_error("Cannot create SSTable file: " + filepath);
    }

    // 跳过 header 占位（最后回填）
    //
    // 文件当前布局：
    // [ (预留 40 字节 header) ][ Block 0 ][ Block 1 ]...[ Bloom ][ Block Index ]
    //
    // 为什么要跳过 header 先不写？
    // → 因为 header 里需要 entry_count 和块索引偏移量，
    //    但我们现在还不知道总共有多少条目，所以先跳过，
    //    写完所有内容后再回填 header。
    out.seekp(HEADER_SIZE);  // 跳过 header

    // ---- 第一阶段：按块写入所有 entry ----
    //
    // 在内存中积累一个块的 entry，满了就一次性写出整个块。

    struct PendingBlock {
        std::string min_key;
        std::string max_key;
        std::vector<std::pair<std::string, std::string>> entries;
        uint32_t data_bytes = 0;   // 仅 entry 数据的字节数（不含块元数据）
    };

    std::vector<std::string>      all_keys;     // 供 Bloom Filter 使用
    std::vector<BlockMeta>        block_index;  // 块索引

    PendingBlock pending;

    // Lambda：将当前积累的块写出到文件
    auto flush_block = [&]() {
        if (pending.entries.empty()) return;
        //记录当前指针作为offset
        uint64_t block_offset = out.tellp();  // 【知识点】tellp() = 当前写入位置

        // 先把整个块序列化到内存缓冲：
        // [min_key][max_key][num_entries][data_bytes][entries...]
        // 因为块尾的 CRC 必须覆盖整个块，所以先算完再一次性写文件
        // 创建缓冲区(空字符串)
        std::string buf;
        //往其中写入hdr数据
        write_string(buf, pending.min_key);
        write_string(buf, pending.max_key);
        write_uint32(buf, static_cast<uint32_t>(pending.entries.size()));
        write_uint32(buf, pending.data_bytes);
        for (const auto& kv : pending.entries) {
            write_string(buf, kv.first);
            write_string(buf, kv.second);
        }

        // 计算crc并且写入磁盘
        uint32_t crc = crc32_checksum(buf.data(), buf.size());
        out.write(buf.data(), buf.size());
        write_uint32(out, crc);

        // 记录到块索引
        BlockMeta meta;
        meta.min_key     = pending.min_key;
        meta.max_key     = pending.max_key;
        meta.offset      = block_offset;
        meta.num_entries = static_cast<uint32_t>(pending.entries.size());
        meta.data_bytes  = pending.data_bytes;
        //留给最后blk_idx写
        block_index.push_back(std::move(meta));

        pending = PendingBlock{};  // 重置
    };

    uint32_t total_count = 0;

    while (it.valid()) {
        // 计算当前 entry 的字节开销：key_len(4)+key + val_len(4)+value
        uint32_t entry_bytes = 4 + static_cast<uint32_t>(it.key().size())
                             + 4 + static_cast<uint32_t>(it.value().size());

        // 如果当前块加上这条 entry 会超出 block_size，先刷掉当前块
        if (!pending.entries.empty() && pending.data_bytes + entry_bytes > block_size) {
            flush_block();
        }

        // 加入当前块
        if (pending.entries.empty()) {
            pending.min_key = it.key();
        }
        pending.max_key = it.key();
        pending.entries.emplace_back(it.key(), it.value());
        pending.data_bytes += entry_bytes;

        all_keys.push_back(it.key());  // 收集 key
        it.next();
        ++total_count;
    }

    // 刷最后一个（不满的）块
    flush_block();

    // ---- 第二阶段：Bloom Filter ----
    uint64_t bloom_offset = 0;
    uint32_t num_hashes = 0;
    uint32_t bitmap_bytes = 0;

    if (bloom_bits_per_key > 0 && total_count > 0) {
        // 计算哈希函数个数
        num_hashes = optimal_num_hashes(bloom_bits_per_key);
        uint64_t total_bits = static_cast<uint64_t>(total_count) * bloom_bits_per_key;
        // bitmap 至少 8 字节（64 bit），且是字节对齐的
        bitmap_bytes = static_cast<uint32_t>((total_bits + 7) / 8);
        if (bitmap_bytes < 8) bitmap_bytes = 8;

        // 构建位图
        std::vector<uint8_t> bitmap(bitmap_bytes, 0);
        for (const auto& k : all_keys) {
            bloom_insert(k, num_hashes, bitmap);
        }

        // 记录 Bloom Filter 区域起始位置，写入文件
        bloom_offset = out.tellp();
        write_uint32(out, num_hashes);
        write_uint32(out, bitmap_bytes);
        out.write(reinterpret_cast<const char*>(bitmap.data()), bitmap_bytes);
    }

    // ---- 第三阶段：Block Index ----
    // 格式: [num_blocks(4B)] [min_key][block_offset(8B)]...
    uint64_t block_index_offset = out.tellp();  // 记下块索引起始位置

    write_uint32(out, static_cast<uint32_t>(block_index.size()));

    for (const auto& bm : block_index) {
        write_string(out, bm.min_key);
        write_uint64(out, bm.offset);
    }

    // ---- 第四阶段：回填 Header ----
    out.seekp(0);  // 回到文件开头
    Header hdr;
    hdr.magic              = MAGIC;
    hdr.version            = VERSION;
    hdr.entry_count        = total_count;
    hdr.block_size         = block_size;
    hdr.block_index_offset = block_index_offset;  // 直接赋值，由 write_uint64 显式小端落盘
    hdr.bloom_offset       = bloom_offset;        // 0 = 无 Bloom Filter
    hdr.padding            = 0;
    write_header(out, hdr);

    out.close();

    // 【知识点】fsync — 数据真正落到物理磁盘
    // 刚才的所有写入可能还在操作系统页缓存（page cache）里，
    // 断电/崩溃时这部分数据会丢失。
    // 这里强制内核把文件的脏页刷到磁盘，保证 SSTable 持久化。
    // 这一步是"先刷 SSTable 再删 WAL"的前提：
    // 只有确认数据已落盘，才能安全删除保护它的 WAL。
    fsync_file(filepath);

    // 返回可读的 SSTable
    SSTable table(filepath);
    return table;
}

// ============================================================================
// 构造 / 析构 / 移动
// ============================================================================
SSTable::SSTable()
    : entry_count_(0), block_size_(0)
{}

SSTable::SSTable(const std::string& filepath)
    : filepath_(filepath)
    , entry_count_(0), block_size_(0)
    , has_bloom_(false), bloom_num_hash_(0)
{
    // 【知识点】打开已有文件并解析 header + bloom + block_index
    file_.open(filepath, std::ios::binary);
    if (!file_.is_open()) {
        throw std::runtime_error("Cannot open SSTable: " + filepath);
    }

    Header hdr = read_header(file_);

    // 验证魔数
    if (hdr.magic != MAGIC) {
        throw std::runtime_error("Invalid SSTable file (bad magic): " + filepath);
    }
    if (hdr.version != VERSION) {
        throw std::runtime_error(
            "Unsupported SSTable version " + std::to_string(hdr.version)
            + " (expected " + std::to_string(VERSION) + "). "
            + "Please rebuild data with current version.");
    }

    entry_count_ = hdr.entry_count;
    block_size_  = hdr.block_size;

    // ---- 读取 Block Index ----
    // 偏移量已由 read_header 按小端解码为真字段，直接取用
    uint64_t block_idx_off = hdr.block_index_offset;

    file_.seekg(block_idx_off);
    uint32_t num_blocks = read_uint32(file_);

    block_index_.reserve(num_blocks);
    for (uint32_t i = 0; i < num_blocks; ++i) {
        std::string min_key    = read_string(file_);
        uint64_t    blk_offset = read_uint64(file_);

        // 保存块索引区的读取位置，因为 read_block_meta 会 seek 到块位置
        uint64_t saved_pos = file_.tellg();

        BlockMeta meta = read_block_meta(file_, blk_offset);
        block_index_.push_back(std::move(meta));

        // 恢复块索引区的读取位置，继续读下一个索引条目
        file_.seekg(saved_pos);
    }

    // ---- 读取 Bloom Filter ----
    // bloom_offset 为 0 表示旧格式/没有 Bloom Filter
    uint64_t bloom_off = hdr.bloom_offset;
    //若存在bloomfilter则进行后续操作
    if (bloom_off > 0 && bloom_off < block_idx_off) {
        // 跳到 Bloom Filter 区域
        file_.seekg(bloom_off);
        bloom_num_hash_ = read_uint32(file_);
        uint32_t bitmap_bytes = read_uint32(file_);

        if (bloom_num_hash_ > 0 && bitmap_bytes > 0 &&
            bloom_off + 8 + bitmap_bytes <= block_idx_off) {
            bloom_bitmap_.resize(bitmap_bytes);
            file_.read(reinterpret_cast<char*>(bloom_bitmap_.data()), bitmap_bytes);
            has_bloom_ = !file_.fail();
        }
    }
    // 如果 bloom_off == 0，has_bloom_ 保持 false（旧文件兼容）
}
//析构定义
SSTable::~SSTable() {
    if (file_.is_open()) {
        file_.close();
    }
}
//使得sstable可以被移动
SSTable::SSTable(SSTable&& other) noexcept
    : filepath_(std::move(other.filepath_))
    , file_(std::move(other.file_))
    , entry_count_(other.entry_count_)
    , block_size_(other.block_size_)
    , block_index_(std::move(other.block_index_))
    , has_bloom_(other.has_bloom_)
    , bloom_num_hash_(other.bloom_num_hash_)
    , bloom_bitmap_(std::move(other.bloom_bitmap_))
    , cache_(other.cache_)
{
    other.entry_count_ = 0;
    other.has_bloom_   = false;
    other.cache_       = nullptr;
}

SSTable& SSTable::operator=(SSTable&& other) noexcept {
    if (this != &other) {
        if (file_.is_open()) file_.close();
        filepath_       = std::move(other.filepath_);
        file_           = std::move(other.file_);
        entry_count_    = other.entry_count_;
        block_size_     = other.block_size_;
        block_index_    = std::move(other.block_index_);
        has_bloom_      = other.has_bloom_;
        bloom_num_hash_ = other.bloom_num_hash_;
        bloom_bitmap_   = std::move(other.bloom_bitmap_);
        cache_          = other.cache_;
        other.entry_count_ = 0;
        other.has_bloom_   = false;
        other.cache_       = nullptr;
    }
    return *this;
}

// ============================================================================
// 查询（Block-based）
//
// 【查找流程】
// 1. Bloom Filter 快速否定
// 2. 在块索引中二分查找 → 找最后一个 min_key ≤ key 的块
// 3. 检查 key 是否在 [min_key, max_key] 区间 → 不在则返回 false
// 4. 读取整个块到内存并校验 CRC → 不匹配抛异常（数据损坏）
// 5. 块内顺序扫描 entry，直到找到 key 或超过 key
// ============================================================================
bool SSTable::get(const std::string& key, std::string& value) const {
    if (!file_.is_open() || block_index_.empty()) {
        return false;
    }

    // ★ Bloom Filter 快速过滤：如果明确不存在，直接返回
    if (!maybe_contains(key)) {
        return false;
    }

    // 第一步：在块索引中二分查找
    // 找最后一个 min_key ≤ key 的块
    // 【知识点】std::upper_bound 返回第一个 min_key > key 的位置
    // 注意：upper_bound 的 comp 签名是 comp(value, element)，即 (key, block)
    auto cmp = [](const std::string& k, const BlockMeta& bm) {
        return k < bm.min_key;
    };
    auto it = std::upper_bound(block_index_.begin(), block_index_.end(), key, cmp);

    // 所有块的 min_key 都比 key 大
    if (it == block_index_.begin()) {
        return false;
    }
    --it;  // 退到最后一个 min_key ≤ key 的块

    // 第二步：检查 key 是否在此块范围内
    if (key > it->max_key) {
        return false;  // key 落在块间隙中
    }

    // 第三步：先尝试读侧 block cache。
    // 命中时块在插入 cache 前已经通过 CRC 校验，可以跳过重复文件 I/O。
    if (cache_ != nullptr) {
        const BlockCache::Block* cached = cache_->find(filepath_, it->offset);
        if (cached != nullptr) {
            return find_in_block_entries(cached->entries,
                                         cached->num_entries,
                                         key, value);
        }
    }

    // 第四步：缓存未命中，读取整个块到内存并校验 CRC
    // 【知识点】这是"静默损坏检测"的关键一步——
    // 磁盘位翻转、坏扇区等不会让读取报错，但会让 CRC 不匹配。
    // 一旦不匹配，宁可抛异常，也不能返回错误数据给上层。
    std::string min_k, max_k;
    uint32_t num_entries, data_bytes;
    std::string entries_buf;
    if (!read_block_verify(file_, it->offset, min_k, max_k,
                           num_entries, data_bytes, entries_buf)) {
        throw std::runtime_error("SSTable checksum mismatch: " + filepath_);
    }

    // 第五步：在内存缓冲中顺序扫描
    bool found = find_in_block_entries(entries_buf, num_entries, key, value);

    // 第六步：只有 CRC 校验通过的块才允许进入 cache。
    // 即使 key 不在这个块里也缓存它，后续同块查询仍能省掉文件 I/O。
    if (cache_ != nullptr) {
        BlockCache::Block block;
        block.min_key    = min_k;
        block.max_key    = max_k;
        block.num_entries = num_entries;
        block.data_bytes  = data_bytes;
        block.entries     = std::move(entries_buf);
        cache_->insert(filepath_, it->offset, std::move(block));
    }
    return found;
}

// ============================================================================
// Bloom Filter 查询
// ============================================================================
bool SSTable::maybe_contains(const std::string& key) const {
    // 如果没有 Bloom Filter（旧文件），保守返回 true（"可能存在"）
    if (!has_bloom_) {
        return true;
    }
    return bloom_check(key, bloom_num_hash_, bloom_bitmap_);
}

// ============================================================================
// 迭代器 — 跨块顺序遍历所有条目
// ============================================================================
struct SSTable::Iterator::Impl {
    std::ifstream file;
    uint32_t block_idx;         // 当前块在 block_index 中的索引
    uint32_t entries_left;      // 当前块还剩多少条未读
    uint32_t total_blocks;
    std::string current_key;
    std::string current_value;
    bool valid_flag;
    std::vector<BlockMeta> block_index;

    // 当前块的条目数据在内存中的缓冲 + 读取游标
    // 【为什么改成缓冲式？】每个块整体读入内存并校验 CRC 后，
    // 在内存里按游标解析条目，比逐条从磁盘读更快，也方便校验
    std::string block_buf_;
    size_t block_cursor_;

    Impl(const std::string& path, const std::vector<BlockMeta>& blk_idx)
        : block_idx(0), entries_left(0)
        , total_blocks(static_cast<uint32_t>(blk_idx.size()))
        , valid_flag(false), block_index(blk_idx)
        , block_cursor_(0)
    {
        file.open(path, std::ios::binary);
        if (!file.is_open() || block_index.empty()) return;

        // 定位到第一个块的 entry 数据起点
        seek_to_block_entries(0);
        // 预读第一条条目
        advance();
    }

    // 将指定块整体读入内存并校验 CRC
    void seek_to_block_entries(uint32_t bi) {
        const auto& bm = block_index[bi];
        std::string min_k, max_k;
        uint32_t num_entries, data_bytes;
        if (!read_block_verify(file, bm.offset, min_k, max_k,
                               num_entries, data_bytes, block_buf_)) {
            // 块数据损坏：CRC 不匹配 → 迭代无法继续
            throw std::runtime_error("SSTable checksum mismatch: block "
                                     + std::to_string(bi));
        }
        entries_left = num_entries;
        block_idx = bi;
        block_cursor_ = 0;
    }

    // 定位到第一个 ≥ target 的条目（O(log n) 定位块 + 块内扫描）
    void seek(const std::string& target) {
        if (block_index.empty()) {
            valid_flag = false;
            return;
        }

        // 第一步：块索引二分查找
        // 找到key会存在的block
        auto cmp = [](const std::string& k, const BlockMeta& bm) {
            return k < bm.min_key;
        };
        //找到其中第一个min_key>=key的block
        auto blk_it = std::upper_bound(block_index.begin(), block_index.end(), target, cmp);

        uint32_t start_block;
        if (blk_it == block_index.begin()) {
            // 如果这个Block前没有任何Block，则从这个block开始查询
            start_block = 0;
        } else {
            //如果这个Block前有Block则从它前一个block开始查询，防止出现键漏在中间的情况
            --blk_it;
            if (target > blk_it->max_key) {
                // target 落在块间隙中，前进到下一个块
                start_block = static_cast<uint32_t>(blk_it - block_index.begin()) + 1;
            } else {
                start_block = static_cast<uint32_t>(blk_it - block_index.begin());
            }
        }

        if (start_block >= total_blocks) {
            valid_flag = false;
            return;
        }

        // 经过上面的操作已经确定了key存在的block，接下来进行block内查询
        seek_to_block_entries(start_block);

        // 第三步：块内顺序扫描，找到第一个 ≥target 的 entry
        while (true) {
            if (entries_left > 0) {
                current_key   = read_string_buf(block_buf_, block_cursor_);
                current_value = read_string_buf(block_buf_, block_cursor_);
                --entries_left;

                if (current_key >= target) {
                    valid_flag = true;
                    return;
                }
            } else {
                // 当前块耗尽，跳到下一个块
                ++block_idx;
                if (block_idx >= total_blocks) {
                    valid_flag = false;
                    return;
                }
                seek_to_block_entries(block_idx);
            }
        }
    }

    // 读取下一条 key-value 到 current_key / current_value
    void advance() {
        while (true) {
            // 当前块还有条目 → 从内存缓冲读取下一条
            if (entries_left > 0) {
                current_key   = read_string_buf(block_buf_, block_cursor_);
                current_value = read_string_buf(block_buf_, block_cursor_);
                --entries_left;
                valid_flag = true;
                return;
            }

            // 当前块耗尽 → 跳到下一个块
            ++block_idx;
            if (block_idx >= total_blocks) {
                valid_flag = false;
                return;
            }
            seek_to_block_entries(block_idx);
        }
    }
};

SSTable::Iterator::Iterator() : impl_(nullptr) {}
SSTable::Iterator::Iterator(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

// PIMPL 析构和移动必须在 .cpp 中定义（Impl 在此才是完整类型）
SSTable::Iterator::~Iterator() = default;
SSTable::Iterator::Iterator(Iterator&&) noexcept = default;
SSTable::Iterator& SSTable::Iterator::operator=(Iterator&&) noexcept = default;

bool SSTable::Iterator::valid() const {
    return impl_ && impl_->valid_flag;
}

void SSTable::Iterator::next() {
    if (impl_) impl_->advance();
}

void SSTable::Iterator::seek(const std::string& key) {
    if (impl_) impl_->seek(key);
}

std::string SSTable::Iterator::key() const {
    return impl_ ? impl_->current_key : std::string{};
}

std::string SSTable::Iterator::value() const {
    return impl_ ? impl_->current_value : std::string{};
}

SSTable::Iterator SSTable::begin() const {
    auto impl = std::make_unique<Iterator::Impl>(filepath_, block_index_);
    return Iterator(std::move(impl));
}

} // namespace lsm
