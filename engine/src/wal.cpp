// WAL 实现 — 预写日志，保障崩溃恢复
#include "wal.h"

#include <cstdint>
#include <cstdio>     // std::remove, std::fopen, std::fwrite, std::fflush
#include <cstring>
#include <fstream>    // std::ifstream（replay 读取用）
#include <iostream>

#ifdef _WIN32
#include <io.h>       // _commit, _fileno (Windows)
#else
#include <unistd.h>   // fsync, fileno (POSIX)
#endif

namespace lsm {

// ============================================================================
// 工具函数 — 和 sstable.cpp 中相同的序列化格式
// 这里独立实现一份，避免 WAL 和 SSTable 互相依赖
// ============================================================================

static void write_uint32(std::FILE* out, uint32_t val) {
    uint8_t buf[4];
    buf[0] = val & 0xFF;
    buf[1] = (val >> 8) & 0xFF;
    buf[2] = (val >> 16) & 0xFF;
    buf[3] = (val >> 24) & 0xFF;
    std::fwrite(buf, 1, 4, out);
}

static uint32_t read_uint32(std::ifstream& in) {
    uint8_t buf[4];
    in.read(reinterpret_cast<char*>(buf), 4);
    return buf[0] | (buf[1] << 8) | (buf[2] << 16) | (buf[3] << 24);
}

static void write_string(std::FILE* out, const std::string& s) {
    write_uint32(out, static_cast<uint32_t>(s.size()));
    std::fwrite(s.data(), 1, s.size(), out);
}

static std::string read_string(std::ifstream& in) {
    uint32_t len = read_uint32(in);
    std::string s(len, '\0');
    in.read(&s[0], len);
    return s;
}

// ============================================================================
// 构造 / 析构
// ============================================================================
WAL::WAL() : file_(nullptr), record_count_(0) {}

WAL::~WAL() {
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

// ============================================================================
// 打开 WAL 文件
// ============================================================================
bool WAL::open(const std::string& filepath) {
    //传参为文件路径
    filepath_ = filepath;
    record_count_ = 0;

    // 打开前先关闭旧句柄（如果有）
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }

    // 【知识点】"ab" — append + binary
    // - a: 追加模式，每次写操作自动定位到文件末尾
    // - b: 二进制模式，不做 \n → \r\n 转换（和原来的 std::ios::binary 一致）
    //
    // 为什么用追加而不是截断（trunc）？
    // 如果文件已存在（上次崩溃残留），追加模式不会清空它。
    // 崩溃恢复时：先 replay 读出全部旧记录 → 再 open 追加新记录，
    // 下次崩溃再 replay 时从头读，新旧记录一起恢复 —— 重放是幂等的，不会出错。
    // 反过来如果用 trunc，一旦恢复过程中崩溃，旧记录就全没了，数据反而丢失。
    file_ = std::fopen(filepath_.c_str(), "ab");
    if (!file_) {
        return false;
    }
    return true;
}

// ============================================================================
// 追加记录
// ============================================================================
bool WAL::append(const std::string& key, const std::string& value) {
    if (!file_) {
        return false;
    }

    // 写入格式：[key_len][key][value_len][value]
    write_string(file_, key);
    write_string(file_, value);
    ++record_count_;
    //这里wal是顺序排列，因为上述的存储结构使得其不能加快读取效率，但因为这是WAL结构所以没太大影响

    // 【知识点】每次写完后 fflush
    // stdio 默认会在内存里攒一批数据再一次性交给操作系统（缓冲）。
    // 如果不 fflush，记录可能一直躺在 C 缓冲区里，进程一崩溃就没了。
    // fflush 把它推进"操作系统页缓存"（page cache），
    // 这样进程崩溃（不是断电）后，重放 WAL 还能找回这些记录。
    // 真正落盘（防断电）由 sync() 里的 fsync 负责。
    if (std::fflush(file_) != 0) {
        return false;
    }
    return true;
}

// ============================================================================
// 强制同步到磁盘
// ============================================================================
void WAL::sync() {
    if (!file_) {
        return;
    }

    // 【知识点】数据从"应用程序"到"物理磁盘"，要穿过三层缓冲：
    //
    //   应用程序 (stdio 缓冲)      ← 这里的 fwrite 只写到这层
    //      ↓ fflush()
    //   操作系统页缓存 (page cache) ← 断电会丢
    //      ↓ fsync() / _commit()
    //   物理磁盘                   ← 这才是"持久化"
    //
    // 以前只做 flush()，只走到第二层：进程崩溃数据还在，
    // 但一断电，页缓存里的数据照样丢。
    // 所以真正的 fsync 必须用操作系统系统调用：
    //   - Windows: _commit()   （把文件缓冲刷到磁盘）
    //   - POSIX:   fsync()     （同步文件数据 + 元数据到磁盘）
    std::fflush(file_);
#ifdef _WIN32
    _commit(_fileno(file_));
#else
    fsync(fileno(file_));
#endif
}

// ============================================================================
// 重放 — 从 WAL 文件恢复数据
// ============================================================================
//重放没有考虑WAL的东西是否已经存在于memtable，因为程序关闭，断电情况下
//replay只在 LSMTree 构造时运行一次，此时 memtable 是刚创建的空表
//还没有任何 put 写入过，所以不用查重，直接把 WAL 全部写进去即可。
//但是可能存在数据写入sstable但wal未删干净的情况，不过此时重放不会导致
//数据出现逻辑错误，语义正确故不用担心
int WAL::replay(const std::string& filepath,
                std::function<void(const std::string&, const std::string&)> callback) {
    // 【知识点】用 std::ifstream 以二进制模式读取
    std::ifstream in(filepath, std::ios::binary);
    if (!in.is_open()) {
        return -1;   // 文件不存在 → 没有需要恢复的数据
    }
//这是调用的具体情况，在函数内会写明用到的函数，后续通过这个函数来call back
//int n = wal.replay("wal.log", [&](const std::string& k, const std::string& v) {
//    memtable->put(k, v);   // ← 这里决定“做什么”
//});
    int count = 0;
    while (!in.eof() && in.peek() != EOF) {
        //这里的in实际上是前文的size，读size进行偏移计算string
        std::string key   = read_string(in);
        std::string value = read_string(in);
        if (in.fail()) {
            break;   // 读到一半文件结束或损坏，停止
        }
        //将得到的kv通过callback传入memtable->put进行恢复操作
        callback(key, value);
        ++count;
    }

    return count;
}

// ============================================================================
// 清理
// ============================================================================
void WAL::close_and_clear() {
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    if (!filepath_.empty()) {
        std::remove(filepath_.c_str());
        filepath_.clear();
    }
    record_count_ = 0;
}

bool WAL::has_data() const {
    return record_count_ > 0;
}

} // namespace lsm
