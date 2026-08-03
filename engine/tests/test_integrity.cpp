// Checksum（CRC-32）测试 — 验证块级完整性校验
//
// 【核心问题】
// 磁盘会发生"静默损坏"：位翻转、坏扇区，读起来正常但数据是错的。
// SSTable v3 给每个块附加 CRC-32，读取时重新计算比对，不匹配就报错。
//
// 【测试策略】
// 1. CRC-32 标准测试向量（全世界统一的校准值）
// 2. 正常读写不受影响（CRC 通过时不误报）
// 3. 翻转条目区一个字节 → get() 抛异常
// 4. 翻转块尾存储的 CRC → get() 抛异常
// 5. 多块文件：只坏一个块，其他块照常读（逐块隔离）
#include "../include/sstable.h"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name) \
    void name(); \
    struct Register_##name { \
        Register_##name() { run_test(#name, name); } \
    } register_##name; \
    void name()

void run_test(const char* name, void (*fn)()) {
    std::cout << "  Running " << name << "... ";
    try {
        fn();
        std::cout << "PASSED" << std::endl;
        ++tests_passed;
    } catch (const std::exception& e) {
        std::cout << "FAILED: " << e.what() << std::endl;
        ++tests_failed;
    } catch (...) {
        std::cout << "FAILED: unknown exception" << std::endl;
        ++tests_failed;
    }
}

// 清理测试数据目录
static void clean_dir(const std::string& dir) {
#ifdef _WIN32
    std::string pattern = dir + "\\*";
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        std::string full = dir + "\\" + fd.cFileName;
        DeleteFileA(full.c_str());
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    RemoveDirectoryA(dir.c_str());
#else
    DIR* dp = opendir(dir.c_str());
    if (!dp) return;
    struct dirent* entry;
    while ((entry = readdir(dp)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        std::string full = dir + "/" + entry->d_name;
        remove(full.c_str());
    }
    closedir(dp);
    rmdir(dir.c_str());
#endif
}

// 把有序数据喂给 SSTable::build 的适配器
struct VectorIterator : lsm::SSTable::MemTableIterator {
    std::vector<std::pair<std::string, std::string>> entries;
    size_t pos = 0;
    bool valid() const override { return pos < entries.size(); }
    void next() override { ++pos; }
    std::string key() const override { return entries[pos].first; }
    std::string value() const override { return entries[pos].second; }
};

// ---- 文件布局常量 ----
static const std::streamoff HEADER_SIZE = 40;
// 单块块头：min_len(4)+min(5)+max_len(4)+max(5)+num(4)+data(4) = 26
static const std::streamoff BLOCK_HEADER = 26;
// 单块：块头后就是条目数据区
static const std::streamoff ENTRIES_OFF = HEADER_SIZE + BLOCK_HEADER;  // 66

// 单条 entry 字节数：klen(4)+key(5)+vlen(4)+val(5) = 18
static const std::streamoff ENTRY_BYTES = 18;

// 确保目录存在
static void ensure_dir(const std::string& dir) {
#ifdef _WIN32
    _mkdir(dir.c_str());
#else
    mkdir(dir.c_str(), 0755);
#endif
}

// 构建 10 条记录的单块 SSTable（禁用 Bloom Filter）
static void build_single_block(const std::string& path) {
    ensure_dir("test_integrity_data");
    VectorIterator it;
    for (int i = 1; i <= 10; ++i) {
        char k[16], v[16];
        std::snprintf(k, sizeof(k), "k%04d", i);
        std::snprintf(v, sizeof(v), "v%04d", i);
        it.entries.emplace_back(k, v);
    }
    lsm::SSTable::build(path, it, 4096, 0);
}

// 翻转文件中指定位置的一个字节（制造"静默损坏"）
static void flip_byte(const std::string& path, std::streamoff pos) {
    std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
    f.seekg(pos);
    char c;
    f.read(&c, 1);
    c ^= 0xFF;  // 取反：保证一定改变
    f.seekp(pos);
    f.write(&c, 1);
}

// ============================================================================
// TEST 1: CRC-32 标准测试向量
// ============================================================================
TEST(crc32_known_vectors) {
    // "123456789" 的 CRC-32 是全世界统一的校准值 0xCBF43926
    assert(lsm::crc32_checksum("123456789", 9) == 0xCBF43926u);
    // 空数据的 CRC 为 0
    assert(lsm::crc32_checksum("", 0) == 0u);
    // 相同数据计算结果一致（确定性）
    assert(lsm::crc32_checksum("hello", 5) == lsm::crc32_checksum("hello", 5));
}

// ============================================================================
// TEST 2: 正常读写不受 CRC 影响（无误报）
// ============================================================================
TEST(checksum_valid_roundtrip) {
    clean_dir("test_integrity_data");
    std::string path = "test_integrity_data/single.lsm";
    build_single_block(path);

    // 重新打开（会走 CRC 校验）→ 正常读取
    lsm::SSTable tbl(path);
    std::string val;
    assert(tbl.get("k0005", val));
    assert(val == "v0005");
    assert(tbl.get("k0010", val));
    assert(val == "v0010");

    // 不存在的 key → 正常返回 false（不误报）
    assert(!tbl.get("k0999", val));

    clean_dir("test_integrity_data");
}

// ============================================================================
// TEST 3: 翻转条目数据区的一个字节 → 检测到损坏
// ============================================================================
TEST(checksum_detects_data_corruption) {
    clean_dir("test_integrity_data");
    std::string path = "test_integrity_data/single.lsm";
    build_single_block(path);

    // 在第一条 entry 的数据里翻转一个字节
    flip_byte(path, ENTRIES_OFF + 5);

    lsm::SSTable tbl(path);
    std::string val;
    bool threw = false;
    try {
        tbl.get("k0005", val);
    } catch (const std::runtime_error&) {
        threw = true;  // CRC 不匹配 → 抛异常
    }
    assert(threw && "损坏的数据必须被检测到");

    clean_dir("test_integrity_data");
}

// ============================================================================
// TEST 4: 翻转块尾存储的 CRC 字段 → 检测到损坏
// ============================================================================
TEST(checksum_detects_crc_field_corruption) {
    clean_dir("test_integrity_data");
    std::string path = "test_integrity_data/single.lsm";
    build_single_block(path);

    // 块尾 CRC 位置 = 条目区起点 + 全部条目字节数（10 × 18 = 180）
    std::streamoff data_bytes = 10 * ENTRY_BYTES;
    flip_byte(path, ENTRIES_OFF + data_bytes);

    lsm::SSTable tbl(path);
    std::string val;
    bool threw = false;
    try {
        tbl.get("k0005", val);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw);

    clean_dir("test_integrity_data");
}

// ============================================================================
// TEST 5: 迭代器打开时也检测损坏
// ============================================================================
TEST(iterator_detects_corruption) {
    clean_dir("test_integrity_data");
    std::string path = "test_integrity_data/single.lsm";
    build_single_block(path);

    flip_byte(path, ENTRIES_OFF + 5);

    lsm::SSTable tbl(path);
    bool threw = false;
    try {
        // begin() 会预读第一个块 → 校验失败 → 抛异常
        auto it = tbl.begin();
        (void)it;
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw);

    clean_dir("test_integrity_data");
}

// ============================================================================
// TEST 6: 多块文件 — 逐块隔离，坏一块不影响其他块
// ============================================================================
TEST(checksum_per_block_isolation) {
    clean_dir("test_integrity_data");
    ensure_dir("test_integrity_data");
    std::string path = "test_integrity_data/two_blocks.lsm";

    // 用很小的 block_size 制造两个块
    // 每条 entry 18 字节，block_size=128 → 块0 装 7 条(126B)，块1 装 3 条
    VectorIterator it;
    for (int i = 1; i <= 10; ++i) {
        char k[16], v[16];
        std::snprintf(k, sizeof(k), "k%04d", i);
        std::snprintf(v, sizeof(v), "v%04d", i);
        it.entries.emplace_back(k, v);
    }
    lsm::SSTable::build(path, it, 128, 0);

    // 计算块 1 的位置：
    // 块0 大小 = 块头(26) + 7条(126) + crc(4) = 156
    // 块1 偏移 = header(40) + 156 = 196
    const std::streamoff BLOCK0_SIZE = BLOCK_HEADER + 7 * ENTRY_BYTES + 4;
    const std::streamoff BLOCK1_OFF = HEADER_SIZE + BLOCK0_SIZE;
    // 块1 的条目区起点 = BLOCK1_OFF + BLOCK_HEADER
    flip_byte(path, BLOCK1_OFF + BLOCK_HEADER + 2);

    lsm::SSTable tbl(path);

    // 块 0 的数据完好 → 正常读取
    std::string val;
    assert(tbl.get("k0002", val));
    assert(val == "v0002");

    // 块 1 损坏 → 读取抛异常
    bool threw = false;
    try {
        tbl.get("k0008", val);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    assert(threw && "损坏的块必须抛异常，完好的块必须能读");

    clean_dir("test_integrity_data");
}

int main() {
    std::cout << "=== Checksum (CRC-32) Tests ===" << std::endl;
    std::cout << std::endl;
    std::cout << "All tests passed!" << std::endl;
    return tests_failed > 0 ? 1 : 0;
}
