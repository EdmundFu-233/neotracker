# 性能实测与容量建议

neotracker 基于 opentracker 2.x。本页比较的上游版本是 `952da59`（2.2.1 之后的 master），两边用相同的编译选项。设计取舍见 [DESIGN](DESIGN) 的 "What neotracker does differently" 一节。

## 改动

- Linux 上每次系统调用最多收发 32 个 UDP 包（recvmmsg、sendmmsg）。只等第一个包，不会为了攒批而延迟。其他系统逐包处理。
- 种子查找先按哈希估算位置，再在附近搜索。IPv4 节点按 48 位整数比较。
- 选取节点使用线程内随机数，去掉除法和做种状态分支。
- 每个分桶维护种子、节点和做种计数，统计接口不再遍历全部种子。
- 分桶数默认 16384（2^14），上游默认 1024。编译时可用 `make OT_BUCKET_BITS=10` 改回。

## 单线程，32 个请求一批

Debian 13 ARM64 容器，虚拟机 2 个 vCPU、4 GiB 内存，宿主机为 Apple Silicon，GCC 14.2，`-O3`。`tests/bench_local.py --count 1000000`，一个 UDP 工作线程，各版本交替运行三轮，取中位数。先插入 100 万个种子，每个种子一个节点，再续报同一批节点，最后向一个热门种子上报 100 万次（5 万个节点，numwant 为 50）。

| 服务端 CPU，微秒/请求 | 上游，1024 桶 | 上游，16384 桶 | neotracker |
| --- | ---: | ---: | ---: |
| 新增种子和节点 | 2.83 | 2.01 | 1.69 |
| 续报 | 2.10 | 2.02 | 1.57 |
| 热门种子 | 3.19 | 3.17 | 1.75 |
| XML 统计接口耗时，毫秒 | 12.9 | 16.1 | 0.17 |
| 100 万种子时的 RSS，MiB | 134.1 | 135.7 | 136.1 |

表中数字已包含运行时计时的开销。吞吐受 Python 客户端限制，因此不列。

## 不同负载与线程数

`tests/udp_scaling.py`，20 万个种子，压测程序与 tracker 共用 2 个 vCPU，两边都是 16384 桶。表中为每秒回复数，两组结果分列。

| 场景 | 上游 | neotracker |
| --- | ---: | ---: |
| 1 个客户端，每次 1 个请求，1 个工作线程 | 34,410 / 33,426 | 33,516 / 33,677 |
| 4 个客户端，各 32 个请求，1 个工作线程 | 481,713 / 493,457 | 539,863 / 558,622 |
| 4 个客户端，各 32 个请求，2 个工作线程 | 589,524 / 499,192 | 735,628 / 742,076 |

逐个收发时没有批量可用，两者相当。压测程序和 tracker 争用 CPU，多线程各轮之间最多相差约 20%，这些数字只适合比较，不代表容量上限。

中等负载下 CPU 有空闲，批量较小（平均 7 到 8 个包），每请求的唤醒开销更高。限速每毫秒 32 个请求、10 万个种子续报、一个工作线程，两轮的服务端 CPU 为：上游 8.04 和 7.73 微秒/请求，neotracker 6.12 和 5.92。同样条件下，本项目基于 2013 年代码的旧优化版为 6.48 和 6.42（它默认由事件循环处理 UDP）。

`tests/soak_local.py` 在 100 万个种子上以每秒 32,000 次的速率完成 400 万次 announce，未缺回复，32 请求整批 P99 为 1.34 ms，最终计数与发送端一致。期间看板接口查询 6,276 次，无错误，P99 为 2.12 ms。Tracker 的 RSS 为 138,792 KiB，看板为 13,624 KiB。

## 公网容量与监控

- 以上都是本机回环结果，未测公网、TLS 和长时间运行。实际容量取决于虚拟网卡包速率、带宽、丢包和热门种子的比例。
- 一个含 50 个 IPv4 节点的 UDP 回复有 320 字节应用数据。加上 IPv4 和 UDP 头，每秒 32,000 个这样的回复约需 **89.1 Mbit/s 出站**。
- 客户端约每 30 分钟上报一次，announce 速率约为 *节点数 / 1800*，另加握手、scrape 和重试。
- 工作线程数从 CPU 核心数开始试。Linux 上每个线程有独立的 socket，由内核按来源地址分流。
- 观察看板的内核丢包计数、steal、批量大小和内存峰值。程序没有内存上限，建议给系统留出余量并设置告警。
- 内核参数见 [README](README.md#linux-kernel-tuning)。

## 复测

脚本只创建回环服务，不访问远程 tracker。需要 Linux、C 编译器、zlib、Python 3 和 Go 1.22 或以上。

```sh
make opentracker public
python3 tests/bench_local.py ./opentracker --count 1000000
cc -O2 -pthread -o /tmp/udp_load tests/udp_load.c
WORKERS="1 2" TORRENTS=200000 python3 tests/udp_scaling.py
python3 tests/soak_local.py
```

功能测试：

```sh
make check-all    # 单元测试、集成测试、sanitizer，需要 clang
make check-local  # 公共版与看板
```

不要用 root 运行集成测试：tracker 会切换到 nobody，读不到测试的临时文件。新开机不足 45 分钟的机器上，`check` 的 clean 模块会失败，因为测试把单调时钟往回拨 45 分钟，上游同样如此。ThreadSanitizer 若报 unexpected memory mapping，用 `setarch -R make check-tsan`。

旧版（2013 年代码）的优化与测量记录保留在 `legacy/2013-base` 分支。
