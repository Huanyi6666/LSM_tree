#pragma once

#include <cstdio>   // std::FILE
#include <functional>
#include <string>

// ============================================================================
// WAL — Write-Ahead Log（预写日志）
//
// 【WAL 解决什么问题？】
// 你的 LSM-tree 写入流程是：put → MemTable → (满了) → flush → SSTable
// 问题：如果进程在 flush 之前崩溃，MemTable 中的数据全部丢失。
//
// WAL 的做法：每次 put 先把这条记录追加到磁盘上的 WAL 文件，然后再写入 MemTable。
//
//   put("k","v") → WAL.append("k","v") → memtable.put("k","v")
//                      ↑
//                 先写磁盘日志
//
// 崩溃后重启：重放 WAL → 恢复 MemTable → 继续正常运行
//
// 【WAL 文件格式】
// 每条记录：[key_length(4B)] [key] [value_length(4B)] [value]
// 和 SSTable 的数据条目格式完全一致（包括墓碑也是普通 value）
//
// 【WAL 的生命周期】
// 1. LSMTree 构造时：检查是否有残留 WAL → 有则重放恢复
// 2. 每次 put/remove：先写 WAL，再写 MemTable
// 3. MemTable flush 到 SSTable 后：清除 WAL（数据已安全落盘）
// 4. 正常关闭时：flush 后 WAL 为空，自然无需恢复
//
// 【为什么清除时机是 flush 后而不是 put 后？】
// 因为 WAL 的唯一目的是保护"还没刷盘的 MemTable 数据"。
// 一旦刷盘完成，SSTable 就是持久化副本，WAL 的使命就完成了
// 而put操作并不直接写入磁盘，仍然存在于memtable，故应在flush后清除
// ============================================================================

namespace lsm {

class WAL {
public:
    WAL();
    ~WAL();

    // 禁止拷贝
    WAL(const WAL&) = delete;
    WAL& operator=(const WAL&) = delete;

    // ---- 写入 ----

    // 打开 WAL 文件准备追加写入
    // 如果文件已存在（上次崩溃残留），会被截断
    bool open(const std::string& filepath);

    // 追加一条记录到 WAL 末尾
    // 返回 true 表示写入成功
    bool append(const std::string& key, const std::string& value);

    // 强制将缓冲数据同步到磁盘（fsync）
    void sync();

    // ---- 恢复 ----

    // 静态方法：重放 WAL 文件中的每一条记录
    // 对每条记录调用 callback(key, value)
    // 返回成功重放的记录数；如果文件打不开返回 -1
    static int replay(const std::string& filepath,
                      std::function<void(const std::string&, const std::string&)> callback);

    // ---- 清理 ----

    // 关闭 WAL 文件并删除它（flush 后调用）
    void close_and_clear();

    // WAL 中是否有未刷盘的数据
    bool has_data() const;

private:
    // 为什么用 C 的 FILE* 而不是 std::ofstream？
    // 因为 fsync 需要操作"文件描述符"（fd），而 std::ofstream 不暴露 fd，
    // 只能做到 flush()（把 C++ 缓冲交给操作系统），无法强制数据落到磁盘。
    // 用 FILE* 就能通过 fileno()/_fileno() 拿到 fd，再调用 fsync/_commit。
    std::FILE* file_;
    std::string filepath_;
    size_t record_count_;   // 已写入的记录数
};

} // namespace lsm
