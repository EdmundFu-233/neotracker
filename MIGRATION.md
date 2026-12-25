# 从旧版迁移到 2.x

neotracker 现在基于 opentracker 2.x（上游 `952da59`，即 2.2.1 之后的 master）。此前的版本基于 2013 年的代码，保留在 `legacy/2013-base` 分支。

## 升级步骤

1. 需要保留种子列表和完成次数时，先导出状态：`curl -o state 'http://127.0.0.1:6969/stats?mode=statedump'`。旧的 `opentracker-public` 不含全量 scrape，无法导出，只能从空状态启动。
2. 更新代码并编译。源文件移到了 `src/`，建议先 `make clean`，再执行 `make` 或 `make public`。
3. 按下文检查编译选项和配置文件。`./opentracker-public -v` 会列出启用的选项。
4. 停止旧进程（SIGINT），启动新版。有状态文件时加 `-l state`。节点不在状态文件里，客户端会在下次上报时重新出现，约 30 分钟恢复。
5. 用新的 `ot-dashboard` 替换旧看板并重启，确认页面出现"底层运行状态"。

回退时检出 `legacy/2013-base` 重新编译即可。旧版需要 libowfat，配置文件也要去掉下文列出的新写法。

## 编译

| 旧版 | 现在 |
| --- | --- |
| 需要 libowfat，用 `LIBOWFAT_HEADERS`、`LIBOWFAT_LIBRARY` 指定 | 不再需要，删掉这两个参数 |
| `WANT_V6` 二选一，默认只有 IPv4 | 同时支持 IPv4 和 IPv6。`WANT_V4_ONLY` 让默认监听地址只用 IPv4 |
| gzip 默认关闭 | 默认包含 `Mk/gzip.mk`。另有可选的 `Mk/zstd.mk` |
| 1024 个分桶，写死 | 默认 16384 个，用 `make OT_BUCKET_BITS=10` 改回 1024 |
| `WANT_LOG_NETWORKS`、`WANT_FULLLOG_NETWORKS` | 已移除 |
| `proxy` 目标 | 上游暂停维护，目前无法编译 |

新增选项：`WANT_DYNAMIC_ACCESSLIST`、`WANT_KEEPALIVE`、`WANT_RESTRICT_FULLSCRAPE`。

系统须支持 IPv6 socket，即使只用 IPv4。以 `ipv6.disable=1` 启动的系统无法运行。glibc 低于 2.36 或使用 musl 时，需要安装 libbsd 并启用 Makefile 中的 `-lbsd`。

## 配置

旧配置项仍然有效，名称不变。行为有以下变化：

- UDP 默认由 1 个工作线程处理，旧版默认走事件循环。写 `workers=0` 恢复旧行为。
- 线程数可以写在监听行上，例如 `listen.udp [::]:6969 workers=2`。`listen.udp.workers` 设置默认值，不再要求写在监听行之前。
- Linux 上每个 UDP 线程有独立的 socket，也各有一份接收缓冲区。
- 未指定监听地址时，同时监听 IPv4 和 IPv6 的 6969 端口。`0.0.0.0` 仍只监听 IPv4，双栈请写 `[::]`。请确认防火墙也覆盖了 IPv6。
- `dashboard/tracker.conf` 改为双栈和 2 个工作线程。

新增配置项：`tracker.announce_interval`、`tracker.announce_jitter`、`tracker.peer_timeout`、`listen.udp.gather`、`listen.tcp.workers`、`listen.shared`、`tracker.empty_torrent_timeout`、`access.fullscrape`、`access.fifo_add`、`access.fifo_delete`、`livesync.cluster.group`。说明见 [opentracker.conf.sample](opentracker.conf.sample)。

## 统计接口

- 移除 `mode=version`、`busy`、`s24s` 和 `fulllog`。版本改用命令行 `-v` 查看。
- `mode=everything` 不再包含 `tracker_id` 和 `version`，新增 `<runtime>`。原有的种子、节点和连接计数字段不变。
- 看板 JSON 保留原有字段，新增 `Rates`、`Host` 和 `Stats` 下的运行时数据。新看板可以读取没有 `<runtime>` 的统计，此时隐藏对应区块。
- 新看板默认公开主机的 CPU、内存、网络和内核参数，不想公开时加 `-host=false`。

## 内核调优

[README 中的内核调优](README.md#linux-kernel-tuning)仍然适用，已有设置不用改。缓冲区大小现在按线程分别计算，估算内存时要乘以工作线程数。

## 移植情况

| 旧版的改动 | 在 2.x 中 |
| --- | --- |
| Linux 批量收发 | 移植到 `src/ot_socket.c`，并缩小了缓冲区 |
| 按哈希估算位置查找种子 | 移植 |
| 节点整数比较 | IPv4 移植，IPv6 用通用二分查找 |
| 线程内随机数、无分支选取节点 | 移植，状态放在每个线程的工作结构里 |
| 分桶统计 | 重写，读取时不再加锁 |
| 连接 ID 按小时轮换 | 重写，改用 SipHash |
| 错误码字节序 | 上游已修复，使用上游实现 |
| HTTP 越界读等安全问题 | 使用上游 2.x 的实现，没有逐条移植旧补丁 |
| 看板、压测与并发测试 | 移植并扩展 |
| `tests/core.c` | 由上游单元测试和新增用例取代 |

实测对比见 [PERFORMANCE.md](PERFORMANCE.md)，设计取舍见 [DESIGN](DESIGN)。

## 跟进上游

两边有共同的 git 历史，可以直接合并：

```sh
git remote add upstream git://erdgeist.org/opentracker
git fetch upstream
git merge upstream/master
make check-all && make check-local
```

容易冲突的文件是 `src/ot_udp.c`、`src/ot_vector.c`、`src/ot_mutex.c`、`src/ot_stats.c` 和 `src/trackerlogic.c`。
