<div align="center">

# KestrelDB

**基于现代 C++20 从零打造的高性能、零依赖嵌入式 LSM-Tree 存储引擎**

[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square&logo=cplusplus&logoColor=white)](https://en.cppreference.com/w/cpp/20)
[![Dependencies](https://img.shields.io/badge/Dependencies-Zero-2ea44f?style=flat-square)]()
[![License](https://img.shields.io/badge/License-MIT-blue?style=flat-square)](LICENSE)
[![Platforms](https://img.shields.io/badge/Platforms-Linux%20%7C%20macOS%20%7C%20Windows-informational?style=flat-square)](docs/ci.yml)

[English](README.md) · [简体中文](README_CN.md) · [架构与磁盘格式文档](docs/architecture.md)

</div>

---

**KestrelDB** 是一个完全使用 **现代 C++20** 从零实现的持久化嵌入式键值存储引擎，**零外部第三方依赖**。参考 RocksDB / LevelDB 的核心分层架构设计，实测提供 **23 万+ QPS 写入**、**近 70 万 QPS 随机点查**、**348 万 QPS 布隆过滤空查拦截** 与 **989 MB/s 有序范围扫描**，完整支持 WAL 崩溃恢复、MVCC 快照隔离、后台 Leveled Compaction 与自研 FastLZ77 块压缩。

---

## 核心工程特性

| 核心模块 | 技术实现细节 |
| :--- | :--- |
| **内存写缓冲（MemTable）** | 指针碰撞 `Arena` 内存池 + 读无锁 `SkipList`（`acquire`/`release` 原子指针），支持 O(1) 近似内存占用统计 |
| **持久化与崩溃恢复** | 32 KiB 分块帧格式 **WAL (`.wal`)** 与 **`MANIFEST`**，全链路 Castagnoli **CRC32C** 校验，可安全容忍断电半写尾记录 |
| **MVCC 快照隔离** | 56 位单调递增序列号编码至 `InternalKey`，支持一致性只读快照，跨越 Flush 与 Compaction 仍精确可读历史版本 |
| **不可变磁盘表（SSTable）** | 4 KiB 前缀压缩 Data Block（带二分检索重启点）、逐块 CRC32C 校验与 48 字节固定魔数 Footer |
| **零依赖块压缩** | 内置 12-bit 哈希表 **FastLZ77** 压缩器，不可压缩数据自动回退原文存储，避免空间膨胀 |
| **布隆过滤器** | Kirsch-Mitzenmacher 双重哈希 Bloom Filter（10 bits/key，实测 **99.19%** 区间内空查零磁盘 I/O 拦截） |
| **分片缓存** | 16 分片线程安全 **Sharded LRU Block Cache**，按 `(file_number, block_offset)` 散列，显著消除高并发读锁竞争 |
| **分层压缩（Compaction）** | 独立后台线程自动执行 L0->L1->Lk 归并、保证 L1+ 键范围严格不重叠，以及快照安全的墓碑与旧版本 GC |
| **工程完备度** | 交互式终端 REPL（`kestreldb-cli`）、YCSB 风格延迟压测套件（`kestreldb-bench`）、16 项单元/崩溃/并发测试、跨平台 GitHub Actions CI |

---

## 整体架构

```mermaid
flowchart TB
    Client["应用层 / 交互式 CLI"]

    subgraph WritePath["写入路径（顺序追加 + 原子批写）"]
        WB["WriteBatch + 单调序列号分配"]
        WAL["预写日志 WAL (.wal)<br/>32 KiB 分块 + CRC32C 校验"]
        MEM["活跃 MemTable<br/>Arena 内存池 + 并发可读 SkipList"]
        IMM["只读 ImmMemTable<br/>（冻结等待后台落盘）"]
    end

    subgraph ReadAccel["读取加速层"]
        CACHE["16 分片线程安全 LRU Block Cache"]
        BLOOM["SSTable 级 Bloom Filter<br/>（双重哈希快速判空）"]
    end

    subgraph Storage["磁盘分层 LSM-Tree"]
        L0["Level 0：键范围可重叠 SSTable<br/>（MemTable 直接 Flush 生成）"]
        L1["Level 1：有序不重叠 SSTable<br/>（容量预算 10 MiB）"]
        L2["Level 2..6：按 10 倍指数扩容<br/>（前缀压缩 + FastLZ77 块压缩）"]
        MAN["CURRENT -> MANIFEST-xxxxxx<br/>（原子更新的版本元数据日志）"]
    end

    BG["后台 Flush 与 Leveled Compaction 线程<br/>（K 路归并 + 快照安全墓碑回收）"]

    Client -->|"Put / Delete / WriteBatch"| WB
    WB -->|"1. 顺序落盘"| WAL
    WB -->|"2. 写入内存跳表"| MEM
    MEM -->|"达到 4 MiB 阈值冻结"| IMM
    IMM -->|"落盘为 SSTable"| BG
    BG -->|"原子提交 VersionEdit"| MAN
    BG -->|"生成 L0 / 触发分层合并"| L0
    L0 -->|"Leveled Compaction"| L1 --> L2

    Client -->|"Get / Snapshot / Range Scan"| MEM
    Client -.->|"未命中"| IMM
    Client -.->|"O(log F) 二分定位文件"| BLOOM
    BLOOM -.->|"可能存在"| CACHE
    CACHE -.->|"缓存未命中 + CRC 校验"| L0
    CACHE -.-> L1
    CACHE -.-> L2
```

详细二进制格式与设计规范请参阅 [docs/architecture.md](docs/architecture.md)。

---

## 实测性能基准

测试环境：**Intel Core i7-14650HX**（Windows 11，GCC 16.1.0 `-std=c++20 -O3`，100,000 条记录，16B Key + 100B 结构化 Value，开启 FastLZ77 压缩 + 10-bit Bloom Filter + 32 MiB 16 分片 LRU 缓存）：

| 测试场景 | 吞吐量 (ops/sec) | 吞吐带宽 (MB/s) | p50 (us) | p95 (us) | p99 (us) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `fillseq`（顺序写） | **230,986** | 25.55 | 3.00 | 6.00 | 9.00 |
| `fillrandom`（随机写 + 自动落盘合并） | **227,631** | 25.18 | 3.00 | 7.00 | 9.00 |
| `readrandom`（随机点查） | **694,879** | 76.87 | 1.00 | 2.00 | 14.00 |
| `readmissing`（区间内空查 / Bloom 拦截） | **3,483,228** | 53.15 | 0.00 | 1.00 | 1.00 |
| `rangescan`（100 键有序范围扫描） | **89,413** | **989.15** | 10.00 | 14.00 | 35.00 |
| `mixed_mt`（4 线程 80% 读 / 20% 写） | **571,945** | 63.27 | 3.00 | 25.00 | 76.00 |

- **布隆过滤拦截率**：`99,187 / 100,000`（**99.19%**）区间内不存在的 Key 直接被拦截，零磁盘块读取。
- **块缓存命中率**：随机点查命中率达 **87.46%**。
- **后台压缩**：全流程自动完成 17 次分层 Compaction（重写 `77.17 MiB`），零读写错误。

---

## 快速构建与运行

### 使用 CMake（Linux / macOS / Windows 通用）

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### 使用 GNU Make

```bash
make -j
make test
make bench
```

### 运行交互式终端 & 压测工具

```bash
./build/kestreldb-cli ./demo_db
./build/kestreldb-bench 100000
```

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
