#include "block_cache.h"

#include <unordered_set>
#include <utility>

namespace lsm {
//构造函数初始化容量
BlockCache::BlockCache(size_t capacity_bytes)
    : capacity_bytes_(capacity_bytes) {
    stats_.capacity_bytes = capacity_bytes_;
}
//析构函数默认销毁
BlockCache::~BlockCache() = default;
//返回block占用内存大小
size_t BlockCache::charge_of(const Block& block) {
    // 用 capacity() 而不是 size()：它更接近实际占用的字符串缓冲区。
    return sizeof(Block)
    //这里加入三个std::string的capacity是因为string的内存会分配到堆
    //sizeof(Block)会少计算这些string的大小
         + block.min_key.capacity()
         + block.max_key.capacity()
         + block.entries.capacity();
}

const BlockCache::Block* BlockCache::find(const std::string& filepath,
                                          uint64_t offset) {
    if (capacity_bytes_ == 0) {//若禁用缓存
        return nullptr;
    }

    Key key{filepath, offset};//调用key构造函数创建key
    auto it = entries_.find(key);
    if (it == entries_.end()) {//若找不到则返回空并且记录一次miss
        ++stats_.misses;
        return nullptr;
    }

    it->second->referenced = true;//clock状态更新
    ++stats_.hits;//记录hit
    return &it->second->block;//返回block引用
}

bool BlockCache::insert(const std::string& filepath, uint64_t offset,
                        Block block) {
    if (capacity_bytes_ == 0) {//若禁用缓存
        ++stats_.bypasses;
        return false;
    }  

    block.charge = charge_of(block);//计算并记录占用内存大小
    if (block.charge > capacity_bytes_) {
        // 单个块比整个 cache 还大，缓存它只会挤掉其他所有块。
        ++stats_.bypasses;
        return false;
    }

    Key key{filepath, offset};
    auto it = entries_.find(key);
    if (it != entries_.end()) {//若已在缓冲区，则更新block并且重新计算内存占用
        // 同一个块被重新读入时更新内容，旧占用先扣掉。
        resident_bytes_ -= it->second->block.charge;
        it->second->block = std::move(block);
        it->second->referenced = true;
        resident_bytes_ += it->second->block.charge;
        ++stats_.inserts;
    } else {//若并未存在于缓冲区则新建entry并且插入到entries和clock中
        auto entry = std::make_unique<Entry>();
        entry->key = key;
        entry->block = std::move(block);
        entry->referenced = true;

        Entry* raw = entry.get();
        resident_bytes_ += raw->block.charge;
        entries_.emplace(std::move(key), std::move(entry));
        clock_.push_back(raw);
        ++stats_.inserts;
    }
    //若插入后占用空间则进行clock淘汰扩容
    while (resident_bytes_ > capacity_bytes_ && !clock_.empty()) {
        evict_one();
    }
    return true;
}

//clock淘汰实现
void BlockCache::evict_one() {
    while (!clock_.empty()) {//这里的!clock_.empty()不可能发生，防御性冗余
        if (hand_ >= clock_.size()) {
            hand_ = 0;
        }
        //引用当前entry
        Entry* entry = clock_[hand_];
        if (entry->referenced) {//先清除referenced
            // 第一次经过只清除引用位；下一圈再考虑淘汰。
            entry->referenced = false;
            hand_ = (hand_ + 1) % clock_.size();
            continue;
        }
        //若referenced不为true则清除entry
        Key key = entry->key;
        resident_bytes_ -= entry->block.charge;
        //逐个在entries和clock中删除数据
        entries_.erase(key);
        clock_.erase(clock_.begin() + static_cast<std::ptrdiff_t>(hand_));
        ++stats_.evictions;//记录一次删除

        if (clock_.empty() || hand_ >= clock_.size()) {
            hand_ = 0;
        }
        return;
    }
}
//compaction导致filepath失效的处理
void BlockCache::invalidate_file(const std::string& filepath) {
    std::vector<Entry*> keep;
    keep.reserve(clock_.size());

    for (Entry* entry : clock_) {//O(n)复杂度，删除更改了的旧entry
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
}

void BlockCache::invalidate_files(const std::vector<std::string>& filepaths){
    if (filepaths.empty() || clock_.empty()) {
        return;
    }

    // 先把旧路径变成哈希集合，避免每个 cache entry 都做一次线性查找。
    std::unordered_set<std::string> dead;
    dead.reserve(filepaths.size());
    for (const auto& path : filepaths) {
        dead.insert(path);
    }

    // 整个 cache 只扫描一次；未失效的指针原样保留。
    std::vector<Entry*> keep;
    keep.reserve(clock_.size());
    for (Entry* entry : clock_) {
        if (dead.find(entry->key.filepath) != dead.end()) {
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
}
void BlockCache::clear() {
    entries_.clear();
    clock_.clear();
    resident_bytes_ = 0;
    hand_ = 0;
    stats_ = Stats{};
    stats_.capacity_bytes = capacity_bytes_;
}

BlockCache::Stats BlockCache::stats() const {
    Stats result = stats_;
    result.resident_bytes = resident_bytes_;
    result.capacity_bytes = capacity_bytes_;
    return result;
}

} // namespace lsm
