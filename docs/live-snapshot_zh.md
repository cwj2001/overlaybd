# 实时快照（Live Snapshot）

[English](live-snapshot.md)

Overlaybd 支持在不停止设备的情况下创建实时快照。该特性允许你捕获可写层的当前状态，并在其之上叠加一个新的可写层。

## 设备 ID（Device ID）

要使用实时快照特性，你需要在创建 overlaybd 设备时指定一个设备 ID。设备 ID 以分号分隔符追加到 config 路径之后：

```bash
echo -n dev_config=overlaybd//root/config.v1.json;123 > /sys/kernel/config/target/core/user_1/vol1/control
```

## 启用 API 服务

在你的 `overlaybd.json` 中添加以下内容：

```json
"serviceConfig": {
    "enable": true,
    "address": "http://127.0.0.1:9862"
}
```

## 创建快照

向 `/snapshot` 端点发送一个 HTTP POST 请求：

```bash
curl -X POST "http://127.0.0.1:9862/snapshot?dev_id=123&config=/path/to/new_config.json"
```

响应将为 JSON 格式：

```json
{
    "success": true,
    "message": "Snapshot created successfully"
}
```

## 创建快照（overlaybd-ublkd）

对于由 `overlaybd-ublkd` 管理的设备，可通过守护进程的 Unix Domain Socket 发送 JSON 请求 `POST /v1/snapshot`：

```bash
curl --unix-socket /var/run/overlaybd-ublk/ublkd.sock \
  -X POST http://localhost/v1/snapshot \
  -d '{"dev_id": 0, "config": "/path/to/new_config.json"}'
```

成功时返回 HTTP `200` 与 `{"ok":true}`，失败时返回 `{"ok":false,"error":"..."}`（`400` 配置非法或只读设备，`404` 设备不存在，`409` 共享设备、设备忙或目标路径冲突，`500` 内部存储错误）。

`overlaybd-ublkd` 会在设备队列线程上暂停接收新的 I/O 请求并等待在途块 I/O 归零后再执行底层的 `ImageFile::create_snapshot`。仅支持独占（exclusive）可写设备。若 `/dev/ublkbN` 之上挂载了文件系统，调用方仍需先冻结并刷盘以保证文件系统级一致性。

## 新配置格式

新的配置文件应将当前的 upper 层作为最后一个 lower 层包含进来：

```json
{
    "lowers": [
        {
            "file": "/opt/overlaybd/layer0"
        },
        {
            "file": "/path/to/current_upper_data.lsmt"
        }
    ],
    "upper": {
        "index": "/path/to/new_upper_index.lsmt",
        "data": "/path/to/new_upper_data.lsmt"
    }
}
```

lowers 由旧的 lowers 追加一层构成（最多 255 层）：第 N+1 个 lower 是旧 upper 的 data 文件经 seal 得到，其 `file` 等于当前 `upper.data` 时原地 seal；为其它绝对路径时，seal 后把 data 文件 rename 到该路径，要求目标不存在、与 data 文件同文件系统，父目录缺失时自动创建。

前 N 项与旧的 lowers 逐字段一致，新 upper 必须为空且与运行设备的虚拟容量、`rwType` 类型族（`sparse` 或 `append`/`hybrid`）一致，且不能与已有 lower、旧 upper 或配置/事务文件路径冲突。请求中省略的顶层属性（`block4k`、`repoBlobUrl`、`download`、`resultFile`、`recordTracePath`）会从当前配置继承；修改 `block4k` 或 `repoBlobUrl` 会被拒绝。旧 upper 的 `upper.index` 快照后不再被引用，可由调用方清理。

## 失败语义与崩溃恢复

提交点是更新 config：之前失败返回 -1、清理事务文件，层结构不变，可立即重试——但若改名回滚失败或遇到歧义状态（见下文），事务文件会被有意保留。提交点之后只剩内存层切换（在 `overlaybd-ublkd` 上还会对新 sealed lower 执行原子的独占到共享锁降级）。若该提交后锁降级因瞬时错误失败，`overlaybd-ublkd` 会保留独占锁并返回 HTTP 500，调用方直接重试同一幂等请求即可完成降级并返回 HTTP 200。描述已提交层结构的请求直接返回成功，调用方传入的 config 不会被消费。

config 旁有两个事务文件：`.snapshot`（待更新的 config 字节，存在即未提交）与 `.snapshot.undo`（仅改名时存在，包含三行换行分隔记录 `<data_path>\n<move_to>\n<st_dev>:<st_ino>\n`，恢复时也兼容不含 `<st_dev>:<st_ino>` 的旧两行格式）。未提交时恢复流程会核对记录的 inode 身份并把 sealed 层移回 `<data_path>`，随后清理两个事务文件；已提交时只清理残留的 `.snapshot.undo`。当恢复检测到歧义状态（例如 `<data_path>` 与 `<move_to>` 同时存在、任一路径为符号链接，或 `<move_to>` 的 inode 与记录的 `<st_dev>:<st_ino>` 不一致）时，设备启动会**有意拒绝打开并保留 `.snapshot` 与 `.snapshot.undo`**；运维人员应先核对两侧文件的 inode 与内容再处置，切勿直接删除事务文件。恢复只覆盖进程崩溃（kill、异常退出），主机掉电不在保证范围内。

seal 失败处理：seal 只追加写，data 尾部仅留下不可达的 index 与 trailer，header 未变，重启后的设备仍可打开，因此不需要回滚。稀疏可写层例外：其映射靠扫描 data 文件重建，因此打开时需要按 `virtual_size` 截断。

## 限制

- 实时快照要求可写 upper 层之下至少存在一个只读 lower 层；不支持仅配置 upper（无 `lowers`）的可写设备，调用时会返回 `EINVAL`（在 `overlaybd-ublkd` 上返回 HTTP 400）。
- upper 为 warpfile（`upper.target`）时，不支持快照。
- 在 TCMU `/snapshot` 路径下，upper 为 hybrid 或 sparse 时写路径不持快照使用的写锁，快照期间需调用方暂停写入；在 `overlaybd-ublkd`（`POST /v1/snapshot`）路径下，队列线程会自动排空在途块 I/O 再执行 restack。
- 同一设备的快照串行执行；快照期间设备的写路径被占用。
