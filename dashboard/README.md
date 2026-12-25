# opentracker 公共看板

看板和 tracker 是两个进程。看板通过本机 HTTP 采集统计，访客只读取静态资源和经过筛选的 JSON。页面支持中文、英文和移动端，无需 Node、数据库、外部字体或 CDN。

## 构建

在仓库根目录执行。需要 C 编译器、make、zlib、Go 1.22+ 和相邻的 libowfat 源码目录。已安装 libowfat 时可通过 Makefile 的 LIBOWFAT_HEADERS 和 LIBOWFAT_LIBRARY 指定位置。

```sh
git clone https://github.com/masroore/libowfat.git ../libowfat
make -C ../libowfat libowfat.a
make public
```

如果已有依赖，跳过克隆。使用近期 macOS SDK 时，此版 libowfat 的头文件和 kqueue 探测需要兼容参数，可用以下命令重新构建依赖，再执行 `make public`。

```sh
make -C ../libowfat -B CFLAGS='-O2 -I. -D_REENTRANT -include stdlib.h -include stdio.h' libowfat.a
```

- `make public` 单独编译 IPv4 版 `opentracker-public`，打开 WANT_RESTRICT_STATS 并关闭全量 scrape。它不会复用普通目标的对象文件。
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

1. 把看板域名和 tracker 域名的 A 记录指向服务器。示例仅提供 IPv4，tracker 域名需要直达 UDP 服务。
2. 使用普通服务账户运行以下两个常驻进程，替换示例域名。建议由系统的服务管理器负责重启。看板和 tracker 位于同一主机及网络命名空间。
3. 将 [Caddyfile](Caddyfile) 的示例域名改为真实看板域名，合并到 Caddy 配置并加载。公网允许 TCP 80/443 和 UDP 6969，保持 TCP 6969 和 8080 仅本机可达。
4. 确认 HTTPS 首页显示统计在线，检查 `/api/status` 的 Online 和 Updated。看板域名的 `/stats?mode=everything` 应为 404。再从外部客户端验证 UDP announce，观察下一次采样中的 UDP 计数。

```sh
./opentracker-public -f dashboard/tracker.conf
./ot-dashboard -announce udp://tracker.example.org:6969/announce
```

[tracker.conf](tracker.conf) 仅公开 UDP。HTTP 统计绑定 127.0.0.1，允许本机读取。切勿把整个 tracker HTTP 端口转发给公网，本机反向代理可能被识别为受信任的统计客户端。若已有公开 HTTP tracker，需独立配置并验证来源地址和统计权限。`-announce` 仅控制页面展示，多个公开地址用逗号分隔，不配置则隐藏地址卡。不要传入私有 passkey 或内部地址。

## 指标和负载

- 统计在线表示最近一次成功读取 XML，不能证明公网 UDP 可达。采集失败保留最后一次成功样本和时间，页面显示中断提示。原始 XML、版本、tracker ID、IP、info hash 和调试字段不会进入公开 API。
- 节点按种子分别计数，同一客户端可被多次统计。下载节点等于节点总数减去做种节点。完成下载表示 tracker 记录的完成事件数。
- TCP 连接数包括采集请求。UDP 连接数取 connect 请求。Announce 和 Scrape 为累计请求数。累计值和运行时间随 tracker 重启重置。
- 默认每 60 秒采一次，`-interval` 支持 10 秒到 10 分钟的整数秒。此版本的 XML 采集汇总 1024 个分桶的计数，超时为 8 秒。旧版 tracker 仍可能遍历全部种子。大型实例建议观察采集耗时并适当调长间隔。多进程部署时每个看板实例会独立采集。
- 最近 24 小时的样本保存在内存中，看板重启后重新积累。各时间窗口每桶保留最后一个样本，每条曲线最多 181 点。四张卡片的小图显示最近一小时。JSON 每次采集后预先序列化，允许共享缓存 5 秒。访客请求不会触发 tracker 查询。
- JSON 的 History 以小时数为键。每行依次为 Unix 秒、做种节点、下载节点、种子总数、累计完成事件、累计 Announce。页面按访客本地时间显示。

## 验证

```sh
make check-local
(cd dashboard && go test -race ./... && go test -bench .)
```

`make check-local` 会编译公共版、普通版和看板。集成测试启动临时回环服务，验证 HTTP 和 UDP 计数、并发查询、断连和退出。Go 测试覆盖字段过滤、异常响应、历史窗口及公开路径。基准测试只测缓存处理函数，不包含网络和 TLS。

## 2 vCPU、8 GiB VPS

参见 [Linux 性能实测和复测步骤](../PERFORMANCE.md)。示例配置保持默认事件循环，不另外开启 UDP 工作线程。
