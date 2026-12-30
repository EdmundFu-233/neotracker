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

## 无缝更新

设置好以后，更新或重启时 tracker 把种子、节点、累计统计和连接 ID 密钥存到硬盘，新版本读取后接着运行，客户端不用重新上报。看板同样保留曲线和排名。

**首次设置**（以 systemd 服务 `neotracker` 和 `neotracker-dashboard` 为例）：

```sh
echo 'tracker.state_file /var/lib/neotracker/state' | sudo tee -a /etc/neotracker/tracker.conf
sudo mkdir -p /etc/systemd/system/neotracker.service.d /etc/systemd/system/neotracker-dashboard.service.d
printf '[Service]\nStateDirectory=neotracker\n' | sudo tee /etc/systemd/system/neotracker.service.d/state.conf
printf '[Service]\nStateDirectory=neotracker-dashboard\n' | sudo tee /etc/systemd/system/neotracker-dashboard.service.d/state.conf
sudo systemctl edit --full neotracker-dashboard   # 在 ExecStart 末尾加 -state /var/lib/neotracker-dashboard/state
sudo systemctl daemon-reload
sudo install -m 755 tools/ot-update /usr/local/bin/
sudo ot-update ./opentracker-public --dashboard ./ot-dashboard --lose-peers
```

`-state` 是新版看板的参数，旧版不认识，所以改完服务后要接着执行最后一步。

**正在运行的旧版没有保存功能，所以第一次升级仍会丢失节点**，要等客户端陆续重新上报，约需一个上报间隔。`--lose-peers` 表示知道这一点。

**以后每次更新**：

```sh
make public
sudo ot-update ./opentracker-public --dashboard ./ot-dashboard
```

指令先确认新程序能在本机运行，再停止旧版、换上新版、核对节点数。新版启动失败、中途退出或丢失节点时，自动换回旧版并恢复节点。旧程序保留为 `.old` 文件。只更新其中一个也可以，服务名不同时用 `--unit` 和 `--dashboard-unit` 指定。需要 Python 3。

- 85 万节点时约 0.3 到 0.7 秒没有回应，322 万节点时约 0.6 秒，这期间丢失的请求由客户端自动重发。数据见 [性能实测](../PERFORMANCE.md)。
- 设置好以后，`systemctl restart neotracker` 和正常重启服务器也会保留节点。停机时间计入节点的年龄，过期的不会恢复。
- 程序崩溃、被强制结束或断电时来不及保存，会从空白开始。
- 状态文件含有全部节点的 IP，只有 tracker 的用户可以读取，载入后立即删除。文件损坏时不会使用，日志里有说明。看板的状态文件只有统计数字。
- 统计 XML 的 `state_kept` 为 1 表示停止时会保存，为 0 时原因见 tracker 日志。

## 限制节点数量

任何人都能上报不存在的节点，一台机器几分钟就能占满几 GB 内存。加上限可以防止。

**会影响性能，默认不编译**，需要时加编译选项：

```sh
make public CPPFLAGS=-DWANT_PEER_LIMITS
```

然后在 tracker 配置里加上限，不写就不限制，修改后要重启 tracker：

```
tracker.max_peers 10000000
tracker.max_torrents 10000000
tracker.max_peers_per_ip 100000
```

| 每次上报占用的 CPU | 新节点 | 已登记的节点 |
| --- | ---: | ---: |
| 不编译 | 1.89 µs | 1.84 µs |
| 编译，但不设上限 | 1.93 µs | 1.84 µs |
| 设 `max_peers` 和 `max_torrents` | 1.90 µs | 1.84 µs |
| 三项都设 | 1.98 µs | 1.92 µs |

ARM64 虚拟机，单线程，20 万个 IP 共 100 万个节点。单次测量的波动最大约 8%，所以只有最后一行（多约 4%）算得上真实差别，前两项测不出影响。

- 没有编译这个功能却在配置里写了上限时，tracker 会在日志里警告 `NO LIMIT in effect`，并照常运行，不限制。
- 到上限后，已登记的节点照常更新，只有新节点不登记，但仍能拿到节点列表。有空位后，下次上报就会登记。
- 1000 万个节点最多约占 1.4 GB（每个节点都在不同种子里时），请按内存大小调整。
- `max_peers_per_ip` 按 IPv4 地址或 IPv6 的 /64 网段计算，同一节点参与多个种子时分别计数。盒子和共用 IP 的宽带用户可能有很多，不要设得太低。一个约 79 万节点的公共 tracker 上，最多的一个 IP 在 5 分钟内上报了 1369 个节点，按它设置的 60 分钟过期粗算约 1.6 万个，10 万约有 6 倍余量。它固定占用 8 MiB。
- 设了上限后，看板页脚会显示节点上限和未登记的次数。各项明细在统计 XML 的 `limits` 里，tracker 日志每小时最多提醒一次。

## 处理版权投诉（DMCA）

**页面**：看板启动时加 `-dmca 你的邮箱`，就会多出 `/dmca` 页面，说明投诉要写明哪些内容，并提供邮件模板，首页顶部会出现“DMCA / 请求屏蔽种子”按钮，页脚也有入口。不加这个参数则没有该页面。邮箱会公开显示。

**首次启用黑名单**：在 tracker 配置里加一行，安装指令，然后重启一次 tracker。`opentracker-public` 已包含黑名单功能，普通版需要编译选项 `-DWANT_ACCESSLIST_BLACK`。

```sh
echo 'access.blacklist /etc/neotracker/blacklist' | sudo tee -a /etc/neotracker/tracker.conf
sudo install -m 755 tools/ot-block /usr/local/bin/
```

**收到投诉后**，SSH 登录服务器执行：

```sh
sudo ot-block add 'magnet:?xt=urn:btih:...' -m "DMCA 2026-001 Example Ltd."   # 磁力链接要加引号
sudo ot-block add 0123456789abcdef0123456789abcdef01234567                    # 或 info hash，可以一次写多个
sudo ot-block add - -m "DMCA 2026-002" < hashes.txt                           # 或从文件读取，每行一个
sudo ot-block remove 0123456789abcdef0123456789abcdef01234567 -m "已撤回"
ot-block list
```

指令让正在运行的 tracker 重新读取名单，不重启，不影响其他种子，并核对 tracker 实际读到的条数。没有生效时会显示 `NOT IN EFFECT` 并返回错误码。只要有一个参数不是 info hash 或磁力链接，就什么都不改。配置不在 `/etc/neotracker/tracker.conf` 时用 `-f` 指定，统计地址不是默认值时用 `-s` 指定。需要 Python 3。

- 屏蔽立即生效：客户端再来上报时拿不到节点，也不会被登记。之前登记的节点只剩计数，到期后消失。
- 名单文件同时是处理记录，保存时间和备注。移除的条目以注释形式保留。文件默认所有本机用户可读，备注里不要写个人信息。
- 只能按 info hash 屏蔽。同一内容重新做种会有新的 hash，需要再次添加。支持 BitTorrent v2。混合种子有 v1 和 v2 两个 hash，都要屏蔽，磁力链接里两个都有时会一起添加。

## 指标和负载

- 统计在线表示最近一次成功读取 XML，不能证明公网 UDP 可达。采集失败保留最后一次成功样本和时间，页面显示中断提示。原始 XML、tracker ID、节点 IP 和 info hash 不会进入公开 API。版本号和提交号会显示在页面上，由正在运行的 tracker 报告。
- 节点按种子分别计数，同一客户端可被多次统计。下载节点等于节点总数减去做种节点。完成下载表示 tracker 记录的完成事件数。
- TCP 连接数包括采集请求。UDP 连接数取 connect 请求。Announce 和 Scrape 为累计请求数。累计值和运行时间随 tracker 重启重置，设置了[无缝更新](#无缝更新)则延续。
- 默认每 60 秒采一次，`-interval` 支持 10 秒到 10 分钟的整数秒。XML 采集只汇总 16384 个分桶的计数，与种子数量无关，超时为 8 秒。多进程部署时每个看板实例会独立采集。
- 最近 24 小时的样本保存在内存中，看板重启后重新积累，加了 `-state 文件` 则在退出时存盘、启动时读回。各时间窗口每桶保留最后一个样本，每条曲线最多 181 点。四张卡片的小图显示最近一小时。JSON 每次采集后预先序列化，允许共享缓存 5 秒。访客请求不会触发 tracker 查询。
- JSON 的 History 以小时数为键。每行依次为 Unix 秒、做种节点、下载节点、种子总数、累计完成事件、累计 Announce。页面按访客本地时间显示。

## 来源、IPv6 和客户端排名

`opentracker-public` 每 8 次上报（不含停止上报）记录 1 次来源网段（IPv4 只到 /24，IPv6 只到 /48）和客户端代号，每个线程在内存里保留最近 2048 条，不记录完整 IP，也不写入磁盘。`/stats?mode=sources` 只回答 `access.stats` 允许的地址。看板每次采样时取走新增部分，换算成国家后只保留总数，公开 API 里只有最近 24 小时的排名。看板重启后重新累计，加了 `-state` 则延续。

页面可以在两种算法之间切换：

- **按网段**（默认）：24 小时内每个网段只算一次，更接近真实用户的分布。少数服务器不停上报时，按上报统计会占去一大半，按网段只算几个。
- **按上报**：抽到多少次就算多少次，反映 tracker 的负载来自哪里。

按网段统计的局限：

- 数的是网段，不是人。一个 /24 里可能有很多用户，运营商共用出口时更多，也可能一个用户换过几个网段。IPv6 的 /48 与 IPv4 的 /24 大小不同，两者的比例只供参考。
- 上报很少的网段可能抽不到，所以网段数偏低。
- 一个网段有多种客户端时，每种各算一次，所以客户端比例相加可能超过 100%。
- 看板不保存网段名单，只保存无法直接还原的统计特征（HyperLogLog），因此网段数是估算，标准误差约 1.6%，几十个以内基本准确。每项最多 8 KB，占用不随网段数继续增长。

国家排名需要 IP 归属地数据。推荐 [DB-IP Lite](https://db-ip.com/db/download/ip-to-country-lite)，免费，每月更新，采用 CC BY 4.0 许可，页面会自动注明来源。没有数据时只隐藏国家排名。

```sh
curl -fL "https://download.db-ip.com/free/dbip-country-lite-$(date +%Y-%m).csv.gz" -o /tmp/dbip.csv.gz
sudo install -m 644 /tmp/dbip.csv.gz /etc/neotracker/dbip-country-lite.csv.gz
./ot-dashboard -geo /etc/neotracker/dbip-country-lite.csv.gz ...
```

替换文件后，看板在下次采样时自动载入，不用重启。启用后看板多占约 30 MB 内存。

- 排名按上报次数计算，不是人数。上报频繁或同时参与多个种子的客户端占比更高。
- 国家根据网段判断，使用 VPN 或代理的算在出口所在地。
- 客户端名称来自它们自报的代号，可以伪造。只显示内置列表里的名称，其他的计入总数但不列出。

## 底层运行状态

以下数据会公开显示，也包含在 `/api/status` 的 Stats.Runtime、Rates、Host 和 Limits 中。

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

这些信息会透露服务器配置和负载。不想公开主机部分时加 `-host=false`。

### AWS 网络配额

在 Amazon EC2 上，PPS、带宽和连接跟踪的限额由 AWS 在服务器之外执行，超出的包本机内核看不到。看板从网卡（ENA）读取这些计数，等同于 `ethtool -S 网卡名 | grep allowance`，不需要安装 ethtool，也不需要 root。公开主机信息时自动显示，用了 `-host=false` 则加 `-ena` 单独开启。其他机器上不显示这一块。

- **超出限额的包**：被延迟或丢弃的包数，左边是最近 24 小时，右边是开机以来。正常应为 0。PPS、带宽或连接跟踪在 24 小时内有增长时，页面会提醒，这时应换更大的实例类型。“AWS 内部服务”只涉及 DNS、时间同步和实例元数据，不影响客户端。
- **连接跟踪剩余额度**：安全组还能跟踪的连接数。AWS 不公布总额度，所以同时列出 24 小时内的最低和最高值，剩余不到最高值的五分之一时提醒。需要 ENA 驱动 2.8.1 以上和 Nitro 实例。
- **让 tracker 流量不占额度**：安全组入站对 tracker 端口放行 `0.0.0.0/0` 和 `::/0`，出站对两者放开全部流量，缺一不可（[AWS 说明](https://docs.aws.amazon.com/AWSEC2/latest/UserGuide/security-group-connection-tracking.html#untracked-connections)）。这时无论有多少节点，剩余额度都基本不变。如果它随节点数下降，说明规则没有全部放开。
- 采样保存在 `-state` 文件里，更新看板后延续。公开的 JSON 在 `Limits` 字段，不含网卡名和实例信息。

连接没有运行时统计的上游 tracker 时，页面只显示原有内容。

## 验证

```sh
make check-local
(cd dashboard && go test -race ./... && go test -bench .)
```

`make check-local` 编译公共版、普通版和看板，启动临时回环服务，验证 HTTP 和 UDP 计数、运行时统计、并发查询、断连和退出，以及无缝更新和失败时的回滚。Go 测试覆盖 AWS 配额的统计、字段过滤、异常响应、历史窗口、速率计算、tracker 重启、`/proc` 解析及公开路径。

性能数据见 [性能实测](../PERFORMANCE.md)，内核参数见 [README](../README.md#linux-kernel-tuning)。
