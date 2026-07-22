// WAL 实现 — 预写日志，保障崩溃恢复
#include "wal.h"

#include <cstdint>
#include <cstdio>     // std::remove
#include <cstring>
#include <iostream>

namespace lsm {

// ============================================================================
// 工具函数 — 和 sstable.cpp 中相同的序列化格式
// 这里独立实现一份，避免 WAL 和 SSTable 互相依赖
// ============================================================================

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

static void write_string(std::ofstream& out, const std::string& s) {
    write_uint32(out, static_cast<uint32_t>(s.size()));
    out.write(s.data(), s.size());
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
WAL::WAL() : record_count_(0) {}

WAL::~WAL() {
    if (file_.is_open()) {
        file_.close();
    }
}

// ============================================================================
// 打开 WAL 文件
// ============================================================================
bool WAL::open(const std::string& filepath) {
    //传参为文件路径
    filepath_ = filepath;
    record_count_ = 0;

    // 【知识点】std::ios::app — 每次写操作自动定位到文件末尾
    // 这样即使文件已存在（崩溃残留），新写入也追加在后面
    //
    // 但更好的做法是先 trunc（截断），确保不会混入上次崩溃的残留数据
    // 因为我们在 flush 后才清 WAL，正常情况下打开时文件应该是空的
    file_.open(filepath_, std::ios::binary | std::ios::app);
    if (!file_.is_open()) {
        return false;
    }
    return true;
}

// ============================================================================
// 追加记录
// ============================================================================
bool WAL::append(const std::string& key, const std::string& value) {
    if (!file_.is_open()) {
        return false;
    }

    // 写入格式：[key_len][key][value_len][value]
    write_string(file_, key);
    write_string(file_, value);
    ++record_count_;
    //这里wal是顺序排列，因为上述的存储结构使得其不能加快读取效率，但因为这是WAL结构所以没太大影响
    if (file_.fail()) {
        return false;
    }
    return true;
}

// ============================================================================
// 强制同步到磁盘
// ============================================================================
void WAL::sync() {
    if (file_.is_open()) {
        // 【知识点】flush() 只是把 C++ 缓冲区的数据交给操作系统，
        // 但不保证操作系统立刻写入物理磁盘。
        // 真正的 fsync 需要 OS 级别的系统调用 — 这里先做 flush，
        // 后续版本可以加上平台相关的 fsync
        file_.flush();
    }
}

// ============================================================================
// 重放 — 从 WAL 文件恢复数据
// ============================================================================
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
    if (file_.is_open()) {
        file_.close();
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
