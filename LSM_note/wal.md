# 类成员
包含3个基础变量:
1.file:指定文件名
2.filepath:文件路径
3.record_count_记录数
和若干public方法:基础的构造析构函数，open打开WAL,append追加数据,sync刷数据到WAL文件,replay重放数据到内存，close_and_clear关闭并且删除WAL文件，has_data检查wal是否存在数据(但暂时没有实际用到这个函数)
# append

传参包括KV，负责把KV写入到内存并且写入page cache，其数据存储形式为
key_len,key,value_len,value，很直接的存储方式因为这是WAL日志，它要做的只是追加重放数据，不用随机访问，所以不用在意数据过大会不会导致很慢的读写
# replay
传参包括WAL的文件与put函数，其会读取WAL的每一个kv对并且通过callback调用put来将数据重放到memtable中
# open
简单提一嘴open打开时ab追加，这样做的好处是可以指针自动定义到文件末尾，而截断wb在恢复途中若崩溃会导致数据丢失，


其余的函数都比较简短就不重复介绍了