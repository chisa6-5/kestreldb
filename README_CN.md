![KestrelDB · C++20 嵌入式键值存储引擎](docs/assets/wordmark.svg)

<p align="center">
  <a href="https://github.com/chisa6-5/kestreldb/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/chisa6-5/kestreldb/actions/workflows/ci.yml/badge.svg?branch=main"></a>
  &nbsp; <a href="https://chisa6-5.github.io/kestreldb/?lang=zh"><strong>打开在线实验室 ↗</strong></a>
  &nbsp; · &nbsp; <a href="README.md">English</a>
  &nbsp; · &nbsp; <a href="docs/architecture.md">存储格式</a>
  &nbsp; · &nbsp; <a href="benchmarks/README.md">性能实验</a>
  &nbsp; · &nbsp; <a href="LICENSE">MIT</a>
</p>

**KestrelDB** 是用 C++20 实现的嵌入式 LSM 树存储引擎，核心库没有第三方运行时依赖。给 `Get` 传入一个 `ReadTrace`，就能看到这次查询排除了哪些表、读到了哪个版本，以及数据块来自文件还是缓存。

[![查询 sensor/0420，Bloom 过滤器排除三张表，最终在 L2 读到版本 211。点击进入交互实验。](docs/assets/explorer-zh.png)](https://chisa6-5.github.io/kestreldb/?lang=zh)

## 三个可以动手验证的实验

[在线实验室](https://chisa6-5.github.io/kestreldb/?lang=zh) 和命令行工具使用同一份 C++ 引擎。浏览器通过 WebAssembly 执行代码，数据保存在当前标签页的内存文件系统中。刷新即可重置，也可以[下载离线包](https://github.com/chisa6-5/kestreldb/archive/refs/heads/gh-pages.zip)，解压后打开 `index.html`。

| 操作 | 看什么 |
| --- | --- |
| [追踪一次读取](https://chisa6-5.github.io/kestreldb/?lang=zh) | 初始查询 `0420` 先排除三张表，再读取 L2 文件中偏移量为 681 的数据块。再点一次「追踪」，观察缓存命中。 |
| [读取已删除的键](https://chisa6-5.github.io/kestreldb/?lang=zh) | 选 `0612`，最新读取遇到删除标记就停止。切到「快照 · 500」能读到旧值。保留快照，依次点「刷盘」和「压实 L0」，验证旧值是否仍在。 |
| [截断预写日志](https://chisa6-5.github.io/kestreldb/?lang=zh#wal) | 在「少 1 字节」和「完整日志」之间切换。三条更新要么全部生效，要么全部跳过。每次调整都会截断独立实验库的日志文件并重新打开数据库。 |

## 编译和运行

准备支持 C++20 的编译器、CMake 和本机构建工具，在仓库根目录执行以下命令。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
./build/kestreldb-cli ./demo-db
```

如果使用 Visual Studio 生成器，程序位于 `build/Release/`。使用 GNU Make 和 POSIX shell 时，也可以运行 `make -j` 和 `make test`。

在一个新数据库中输入下面的命令。

```text
put sensor:1 22
snap
put sensor:1 30
flush
compact 0
files
explain sensor:1 1
explain sensor:1
```

第一次读取按快照 1 查找，得到旧值。第二次读取拿到最新值，直接命中同一数据块的缓存。

```text
Read at sequence 1
  MemTable  miss
  L1 #5  value @1  file offset=0
"22"
Read at sequence 2
  MemTable  miss
  L1 #5  value @2  cache offset=0
"30"
```

## 接入自己的 C++ 项目

先将头文件、静态库和 CMake 配置安装到本地目录。下面的[独立示例](examples/trace/main.cc)会链接安装好的库，执行原子批写与单层压实，再分别读取快照和最新版本。

```sh
cmake --install build --config Release --prefix ./out
cmake -S examples/trace -B build/trace -DCMAKE_PREFIX_PATH="$PWD/out" -DCMAKE_BUILD_TYPE=Release
cmake --build build/trace --config Release
./build/trace/trace
```

在自己项目的 `CMakeLists.txt` 中链接导出的目标。

```cmake
find_package(KestrelDB CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE KestrelDB::kestreldb)
```

需要追踪时，通过 `ReadOptions` 传入结果对象。每次查询都会清空上一次的记录，并发查询应各自使用独立对象。

```cpp
kestreldb::ReadTrace trace;
std::string value;
auto status = db->Get({.trace = &trace}, "sensor:1", &value);
for (const auto& probe : trace.probes) {
  std::cout << probe.ResultName() << "  " << probe.BlockName() << '\n';
}
```

[数据库接口](include/kestreldb/db.h) · [配置参数](include/kestreldb/options.h) · [追踪字段](include/kestreldb/diagnostics.h)

## Bloom 过滤器和块缓存各自带来多少收益？

下表是每秒操作数。每种配置独立运行 **5 轮取中位数**，每轮 10 万个键。测试机为 Intel Core i7-14650HX，系统为 Windows 11，编译器为 GCC 16.1.0。工作集能放进 32 MiB 的块缓存。写入启用 WAL，`sync=false`。

| 负载 | 两者开启 | 关闭 Bloom | 关闭块缓存 |
| --- | ---: | ---: | ---: |
| 随机读取命中 | 713,313 | 721,012 | 83,167 |
| 查询不存在的键 | 3,542,582 | 1,313,836 | 2,698,473 |
| 每次扫描 100 个键 | 98,135 | 98,551 | 22,126 |

Bloom 的收益主要来自空查询。10 万次空查询中，开启过滤器后，块缓存探测次数从 99,997 降到 810。对于确定存在的键，这组测试中关闭过滤器反而略快。

[测试过程与 p99 延迟](benchmarks/README.md) · [15 轮原始数据](benchmarks/results/windows-gcc.json) · [复现实验](benchmarks/compare.py)

## 实现与边界

| 路径 | 实现 |
| --- | --- |
| 写入 | [原子批次](include/kestreldb/write_batch.h)先追加到带 CRC32C 校验的[预写日志](src/db/wal.cc)，再插入由内存池分配的[跳表](src/db/skiplist.h)。 |
| 读取 | [版本选择](src/db/version_set.cc)按新到旧的顺序查找 L0，更深的每层至多查一张表。[SSTable](src/table/table.cc) 使用 Bloom 过滤器、重启点和分片 LRU 缓存。 |
| 压实 | [归并逻辑](src/db/compaction.cc)保留最老快照需要的版本，同一用户键不会被拆到两个输出文件中。数据块按压缩收益选择是否启用 [LZ77](src/util/compression.cc)。 |
| 恢复 | [故障测试](tests/test_recovery.cc)覆盖日志和清单损坏、批次截断、日志丢失、数据块损坏，以及写进程跳过析构直接退出后重新打开数据库。 |

原生版本对目录加独占锁，多线程应共享同一个数据库句柄。快照只在当前句柄内有效，关闭前应释放。默认写入会刷新标准库缓冲区，需要逐次请求文件同步时使用 `{.sync = true}`。现有测试验证了进程退出和文件损坏场景，未验证不同设备和文件系统上的断电持久性。详见[架构说明](docs/architecture.md)。
