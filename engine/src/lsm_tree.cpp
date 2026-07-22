// LSMTree 实现 — LSM-Tree 引擎的总控制器
#include "lsm_tree.h"
#include "memtable.h"
#include "sstable.h"
#include "wal.h"

#include <algorithm>   // sort
#include <cstdio>      // sprintf, sscanf
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <direct.h>    // _mkdir (Windows)
#include <windows.h>   // FindFirstFile, FindNextFile
#else
#include <dirent.h>    // opendir, readdir
#include <sys/stat.h>  // mkdir (POSIX)
#endif

namespace lsm {

// ============================================================================
// MemTable → SSTable::MemTableIterator 适配器
// ============================================================================
class MemTableFlushAdapter : public SSTable::MemTableIterator {
public:
    explicit MemTableFlushAdapter(const MemTable& mt) : it_(mt.begin()) {}

    bool valid() const override        { return it_.valid(); }
    void next() override               { it_.next(); }
    std::string key() const override   { return it_.key(); }
    std::string value() const override { return it_.value(); }

private:
    // 注意：这里只持有迭代器的拷贝，不持有 MemTable 的引用。
    // 调用者需要保证 MemTable 在迭代期间存活。
    MemTable::Iterator it_;
};

// ============================================================================
// 工具：扫描目录中已有的 SSTable 文件
// ============================================================================
static std::vector<std::string> find_sstable_files(const std::string& dir) {
    std::vector<std::string> result;//提前声明result

#ifdef _WIN32
    // Windows: 用 FindFirstFile / FindNextFile
    std::string pattern = dir + "\\sstable_*.lsm";//构造搜索字符串，"路径"\\sstabel_*.lsm
    WIN32_FIND_DATAA fd;
    HANDLE hFind = FindFirstFileA(pattern.c_str(), &fd);//使用pattern作为参数查找文件传入fd
    if (hFind == INVALID_HANDLE_VALUE) {
        return result;  // 若没有匹配的文件则返回空字符串
    }
    //若有则把当前filename推入result
    //并且重复找下一个匹配文件，最后关闭查找
    do {
        result.push_back(fd.cFileName);
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    //最后会得到result为一个包含所有sstable_*.lsm文件名的vector
#else
    // 获取目录流
    DIR* dp = opendir(dir.c_str());
    //若目录不存在则直接返回空result
    if (!dp) return result;
    struct dirent* entry;
    while ((entry = readdir(dp)) != nullptr) {
        std::string name = entry->d_name;
        // 简单匹配: 以 sstable_ 开头，以 .lsm 结尾
        if (name.find("sstable_") == 0 &&
            name.find(".lsm") == name.size() - 4) {
            result.push_back(name);
        }
    }
    closedir(dp);
#endif
    return result;
}

// ============================================================================
// 构造 / 析构
// ============================================================================
LSMTree::LSMTree(const std::string& data_dir, size_t memtable_limit)
    : data_dir_(data_dir)
    , memtable_limit_(memtable_limit)
    , memtable_(std::make_unique<MemTable>(memtable_limit))
    , sstable_seq_(0)
{
    // 确保数据目录存在
    #ifdef _WIN32
        _mkdir(data_dir_.c_str());
    #else
        mkdir(data_dir_.c_str(), 0755);
    #endif

    // 扫描已有 SSTable 文件，按序号加载
    auto files = find_sstable_files(data_dir_);
    // 按文件名排序（等同于按序号排序，因为 sstable_000001 的字典序=数字序）
    std::sort(files.begin(), files.end());

    int max_seq = -1;
    for (const auto& fname : files) {
        std::string full_path = data_dir_ + "/" + fname;
        try {
            auto sst = std::make_unique<SSTable>(full_path);
            sstables_.push_back(std::move(sst));
        } catch (const std::exception& e) {
            std::cerr << "[LSMTree] Warning: cannot open " << full_path
                      << ": " << e.what() << std::endl;
        }

        // 从文件名中提取序号
        int seq = 0;
        std::sscanf(fname.c_str(), "sstable_%d.lsm", &seq);
        if (seq > max_seq) max_seq = seq;
    }
    sstable_seq_ = max_seq + 1;  // 接着最大序号后面编号

    // 新加载的 SSTable 保存在 sstables_ 中
    // 注意：find_sstable_files 返回的是按文件名排序（等同于按序号），
    // 所以越新的文件越靠后。但我们的 get 是从前向后查（0 = 最新），
    // 所以需要反转。
    std::reverse(sstables_.begin(), sstables_.end());

    // ---- WAL 崩溃恢复 ----
    // WAL 文件路径：data_dir/wal.log
    // 每次 flush 后会 close_and_clear()（删除 WAL 文件）
    // 所以如果 WAL 文件存在 = 上次没有正常 flush = 需要恢复
    wal_ = std::make_unique<WAL>();
    std::string wal_path = data_dir_ + "/wal.log";
    //这里的recover只是一个返回值，但实际上已经进行了重放操作并且把重放次数记录下来了
    int recovered = WAL::replay(wal_path, [this](const std::string& key, const std::string& value) {
        // 将 WAL 中的每条记录重放到 MemTable
        // 注意：墓碑值（TOMBSTONE）也会被重放，恢复删除状态
        memtable_->put(key, value);
    });

    if (recovered > 0) {
        std::cout << "[LSMTree] WAL recovery: replayed " << recovered
                  << " records into MemTable" << std::endl;

        // 恢复后如果 MemTable 满了，立刻刷盘
        if (memtable_->is_full()) {
            flush_memtable();
        }
    } else if (recovered == -1) {
        // WAL 文件不存在 → 正常情况（上次关闭时已 flush）
    }

    // 打开 WAL 准备接收新的写入
    // 注意：即使 WAL 文件刚被 replay 过，open() 也会追加写入
    // 这在 flush 之前没问题，因为 flush 会 close_and_clear()
    wal_->open(wal_path);
}

LSMTree::~LSMTree() {
    // 关闭前把 MemTable 中剩余数据刷盘
    try {
        flush();
    } catch (const std::exception& e) {
        // 析构函数中不抛出异常（会导致 std::terminate）
        std::cerr << "[LSMTree] flush on destroy failed: " << e.what() << std::endl;
    }
}

// ============================================================================
// 文件名生成
// ============================================================================
std::string LSMTree::next_sstable_path() const {
    // 文件名格式：data_dir/sstable_000001.lsm
    // sstable_seq_ 自增，保证不重名
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s/sstable_%06d.lsm",
                  data_dir_.c_str(), sstable_seq_);
    return std::string(buf);
}

// ============================================================================
// 内部：刷盘
// ============================================================================
void LSMTree::flush_memtable() {
    // 若没有任何数据则不做操作直接返回
    if (memtable_->size() == 0) {
        return;
    }

    // 1. 把旧 MemTable 移出来，换上新的空 MemTable
    //    这样后续的写入可以立刻进入新 MemTable，不阻塞
    auto old_memtable = std::move(memtable_);
    memtable_ = std::make_unique<MemTable>(memtable_limit_);

    // 2. 获取下一个memtable应该取的名字
    std::string path = next_sstable_path();
    ++sstable_seq_;
    //把旧的memtable放入适配器做成sstable
    MemTableFlushAdapter adapter(*old_memtable);
    auto sstable = std::make_unique<SSTable>(
        SSTable::build(path, adapter)
    );

    // 3. 新 SSTable 插入列表最前面（最新）
    sstables_.insert(sstables_.begin(), std::move(sstable));

    // flush之后要做的就是同步wal，把旧的wal同步，再创建新的wal

    // 4. WAL 使命完成 — 旧 MemTable 数据已安全写入 SSTable
    //    先同步到磁盘确保 WAL 在物理介质上，然后删除
    wal_->sync();
    wal_->close_and_clear();
    // 立即重新打开 WAL，为新的 MemTable 做准备
    //这里的操作是删除wal再重新创建，因为前面已经把wal sync保存了
    std::string wal_path = data_dir_ + "/wal.log";
    wal_->open(wal_path);
}

// ============================================================================
// put
// ============================================================================
void LSMTree::put(const std::string& key, const std::string& value) {
    // 【WAL 的核心】先写日志，再写内存
    // 顺序不能反：如果先写 MemTable 再写 WAL，而写完 MemTable 后崩溃，
    // WAL 里没这条记录 → 重启后数据丢失
    wal_->append(key, value);
    memtable_->put(key, value);

    // 如果 MemTable 满了，触发刷盘
    if (memtable_->is_full()) {
        flush_memtable();
    }
}

// ============================================================================
// get — LSM-tree 的查找逻辑（LSM-tree 的核心算法之一）
//
// 【查找顺序】
// MemTable → SSTable[0] → SSTable[1] → ... → 找不到
//   ↑最新                     ↑较旧           ↑最旧
//
// 【为什么从新往旧查？】
// 因为同一个 key 可能在多个层级中出现（更新/删除产生了新版本）。
// 最新版本一定在最上层 → 一旦找到就立即返回（包括墓碑）。
// ============================================================================
bool LSMTree::get(const std::string& key, std::string& value) {
    // 第一步：查 MemTable（最新数据）
    // 用 get_raw() 而不是 get()，因为我们需要知道 key 是否被标记为墓碑。
    // 如果是墓碑 → 直接返回 false，不去 SSTable 中找旧值。
    std::string raw;
    if (memtable_->get_raw(key, raw)) {
        if (raw == TOMBSTONE) {
            return false;   // 最新版本是墓碑 → key 已删除
        }
        value = raw;
        return true;
    }

    // 第二步：从新到旧查 SSTable
    for (const auto& sst : sstables_) {
        std::string val;
        if (sst->get(key, val)) {
            if (val == TOMBSTONE) {
                return false;   // 墓碑 — key 已被删除
            }
            value = val;
            return true;
        }
    }

    return false;  // 所有层级都没找到
}

// ============================================================================
// remove
// ============================================================================
void LSMTree::remove(const std::string& key) {
    // 删除 = 写入墓碑
    // 直接调用 put(key, TOMBSTONE)，这样 WAL 中也会记录墓碑
    // → 崩溃恢复后删除状态不会丢失
    put(key, TOMBSTONE);
}

// ============================================================================
// 强制刷盘
// ============================================================================
void LSMTree::flush() {
    flush_memtable();
}

} // namespace lsm
