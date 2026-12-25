# neotracker 公共看板

看板和 tracker 是两个进程。看板通过本机 HTTP 采集统计，访客只读取静态资源和经过筛选的 JSON。页面支持中文、英文和移动端，无需 Node、数据库、外部字体或 CDN。

## 构建

在仓库根目录执行。需要 C 编译器、make、zlib 和 Go 1.22+，不再需要 libowfat。

```sh
make public
```

- `make public` 编译 `opentracker-public` 和看板。公共版打开 WANT_RESTRICT_STATS，不含全量 scrape，同时支持 IPv4 和 IPv6。
- `make dashboard` 只生成 `ot-dashboard`。修改前端后要重新构建并重启看板。
- 普通 `make` 保留原配置，默认不限制统计访问。不要直接用它替换公共版。

## 本机预览

在两个终端分别运行下列命令，使用普通用户即可。第一条命令仅监听回环地址。

```sh
./opentracker-public -i 127.0.0.1 -p 6969 -P 6969 -A 127.0.0.1
```

```sh
./ot-dashboard -interval 10s -announce udp://127.0.0.1:6969/announce
```

打开 <http://127.0.0.1:8080/>。新 tracker 的计数从零开始，趋势线需要至少两个样本。若已有本机 tracker，可在看板启动时用 `-source 'http://127.0.0.1:6969/stats?mode=everything'` 指定它的私有 XML 地址。

## 公网部署

1. 把看板域名和 tracker 域名的 A 记录指向服务器。如有 IPv6，再加 AAAA 记录。tracker 域名需要直达 UDP 服务。
2. 使用普通服务账户运行以下两个常驻进程，替换示例域名。建议由系统的服务管理器负责重启。看板和 tracker 位于同一主机及网络命名空间。
3. 将 [Caddyfile](Caddyfile) 的示例域名改为真实看板域名，合并到 Caddy 配置并加载。公网允许 TCP 80/443 和 UDP 6969，保持 TCP 6969 和 8080 仅本机可达。
4. 确认 HTTPS 首页显示统计在线，检查 `/api/status` 的 Online 和 Updated。看板域名的 `/stats?mode=everything` 应为 404。再从外部客户端验证 UDP announce，观察下一次采样中的 UDP 计数。

```sh
./opentracker-public -f dashboard/tracker.conf
./ot-dashboard -announce udp://tracker.example.org:6969/announce
```

[tracker.conf](tracker.conf) 仅公开 UDP，默认两个工作线程，可按 CPU 核数修改 `workers`。HTTP 统计绑定 127.0.0.1，允许本机读取。切勿把整个 tracker HTTP 端口转发给公网，本机反向代理可能被识别为受信任的统计客户端。若已有公开 HTTP tracker，需独立配置并验证来源地址和统计权限。`-announce` 仅控制页面展示，多个公开地址用逗号分隔，不配置则隐藏地址卡。不要传入私有 passkey 或内部地址。

## 指标和负载

- 统计在线表示最近一次成功读取 XML，不能证明公网 UDP 可达。采集失败保留最后一次成功样本和时间，页面显示中断提示。原始 XML、版本、tracker ID、节点 IP 和 info hash 不会进入公开 API。
- 节点按种子分别计数，同一客户端可被多次统计。下载节点等于节点总数减去做种节点。完成下载表示 tracker 记录的完成事件数。
- TCP 连接数包括采集请求。UDP 连接数取 connect 请求。Announce 和 Scrape 为累计请求数。累计值和运行时间随 tracker 重启重置。
- 默认每 60 秒采一次，`-interval` 支持 10 秒到 10 分钟的整数秒。XML 采集只汇总 16384 个分桶的计数，与种子数量无关，超时为 8 秒。多进程部署时每个看板实例会独立采集。
- 最近 24 小时的样本保存在内存中，看板重启后重新积累。各时间窗口每桶保留最后一个样本，每条曲线最多 181 点。四张卡片的小图显示最近一小时。JSON 每次采集后预先序列化，允许共享缓存 5 秒。访客请求不会触发 tracker 查询。
- JSON 的 History 以小时数为键。每行依次为 Unix 秒、做种节点、下载节点、种子总数、累计完成事件、累计 Announce。页面按访客本地时间显示。

## 底层运行状态

以下数据会公开显示，也包含在 `/api/status` 的 Stats.Runtime、Rates 和 Host 中。

- **速率和耗时**：取最近两次采样之差，只有一次样本时取启动以来的平均。Announce 和 scrape 含 HTTP 与 UDP。
- **单请求均摊耗时**：收到一批请求到全部回复交给内核的时间，除以请求数，分为处理和发送两部分，不含接收系统调用和内核协议栈。
- **整批耗时分布和 P50、P99**：同一批的每个请求都按整批耗时计。区间按 2 的幂划分，因此显示的是上界。
- **单次系统调用收包数**：Linux 上限 32，其他系统固定为 1。
- **节点续报间隔**：节点再次上报时距上次的分钟数。正常客户端集中在设定的上报间隔附近（默认 30 分钟），大量短间隔说明有客户端频繁重报。
- **连接 ID 被拒率**：被拒次数除以需要带 ID 的 UDP 请求（announce、scrape 和被拒的请求），不含 connect。左边是最近两次采样之间，右边是启动以来。ID 只对领取它的 IP 有效，多出口客户端共用一个 ID 时会被拒，被拒率偏高不等于服务器故障。
- **锁占用**：线程发现分桶已被锁住的次数和等待时间。
- **清理**：每两分钟扫完全部分桶。显示上一轮实际工作时间和占用单个分桶最久的一次。
- **内存峰值**：进程自启动以来的最大 RSS，不是当前值。每节点内存由它除以当前节点数得出，仅供参考。
- **主机与内核**：看板在 Linux 上读取 `/proc`，包括 CPU 型号与占用、内存、负载、内核版本、默认路由网卡的包速率和带宽、UDP 缓冲区与软中断丢包、连接跟踪和相关内核参数。不含主机名、IP 和网卡名。读不到的项目不显示，macOS 上整个区块隐藏。看板需与 tracker 在同一主机和网络命名空间。
- **连接跟踪表使用率**：防火墙的连接跟踪表已用条数除以上限，达到 80% 时页面会提醒。表满后内核丢弃新客户端的包，tracker 自己的计数看不出来，只会体现在“连接跟踪丢包”里。该计数自开机累计，偶尔也含其他原因。Ubuntu 的内核不提供它，此时不显示，可用 `sudo dmesg | grep 'table full'` 查看。处理方法见 [README](../README.md#linux-kernel-tuning)。

这些信息会透露服务器配置和负载。不想公开主机部分时加 `-host=false`。连接没有运行时统计的上游 tracker 时，页面只显示原有内容。

## 验证

```sh
make check-local
(cd dashboard && go test -race ./... && go test -bench .)
```

`make check-local` 编译公共版、普通版和看板，启动临时回环服务，验证 HTTP 和 UDP 计数、运行时统计、并发查询、断连和退出。Go 测试覆盖字段过滤、异常响应、历史窗口、速率计算、tracker 重启、`/proc` 解析及公开路径。

性能数据见 [性能实测](../PERFORMANCE.md)，内核参数见 [README](../README.md#linux-kernel-tuning)。
