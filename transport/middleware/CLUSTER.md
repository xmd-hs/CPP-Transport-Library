# 集群与进程内 TLS

单机可关闭集群；配置 Redis 后支持多节点。`cluster_replicas=0` 保留下述纯路由模式；设置为 2..8 可启用实际文件复制、迁移和故障接管，配置与一致性边界见 [STORAGE.md](STORAGE.md)。

## 进程内 TLS

配置 `tls_enable=1`，并设置 `tls_cert_file` / `tls_key_file`。中间件在 `tls_port` 上用 OpenSSL 终结 TLS，再把明文中继到本机 CLDT 数据端口。`FileTransferServer` / sendfile 路径无需改动。

客户端 SDK：开启 TLS，连 `tls_port`（用法与原先连 stunnel 类似）。`deploy/stunnel-server.conf` 仍可作为外部 TLS 代理备选。

自签证书示例：

```bash
openssl req -x509 -newkey rsa:2048 -keyout key.pem -out cert.pem -days 365 -nodes
```

## 分布式节点

配置 `redis_host` 后启用：

1. 每个进程以租约 TTL 注册 `cldt:node:{id}`，并定期心跳续约。
2. 路径归属对存活节点做 **Rendezvous（最高随机权重）哈希**，无需中心分配器。
3. 非 owner 节点上的上传/下载会被协议错误拒绝，并提示先查 `GET /owner?path=...`。
4. 任务元数据写入 `cldt:task:{id}`；`GET /tasks/{id}` 可经 Redis 解析；取消请求可转发到 owner 的 status 端口。

```bash
# 节点 A / B 使用不同 conf（不同 port、node_id、advertise_*）
./build/bin/cldt_middleware conf/node-a.conf
./build/bin/cldt_middleware conf/node-b.conf

curl 'http://127.0.0.1:9100/owner?path=docs/a.bin'
# 返回 owner 的 data_ip/data_port；SDK 连该数据端口即可
```

`redis_host` 为空时保持单机行为。客户端 SDK **不依赖** Redis，也不依赖集群 HTTP。

## 与 SDK 的边界

| 组件 | 是否必需 |
|---|---|
| 只嵌 SDK 传文件 | 否，任意 CLDT 服务端即可 |
| 只跑单机中间件 | 否，不必开 Redis / TLS |
| 集群 + TLS 演示 | 中间件侧配置；SDK 仅按需开 TLS 并连正确数据端口 |
