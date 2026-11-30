# IMU 链路验证接收端

使用 Python 3.8+ 标准库和独立 SQLite 文件。接收端用 `/imu/validate/` 前缀，网页原有的 `/imu/api/` 路由和数据库独立运行。

## 启动

在运行环境中设置 `GLOVE_VALIDATION_TOKEN`，给固件和导出工具配置同一值。用可写的数据目录启动进程。

```sh
python3 validation_server/recorder.py --port 8767 --db /var/lib/glove-validation/captures.sqlite3
```

部署在 `127.0.0.1:8767`。在现有 HTTPS 站点配置中添加该路径的反向代理。

```nginx
location ^~ /imu/validate/ {
    client_max_body_size 8k;
    proxy_http_version 1.1;
    proxy_set_header Connection "";
    proxy_request_buffering off;
    proxy_pass http://127.0.0.1:8767;
}
```

## 接口

请求携带 `Authorization: Bearer <token>`。

| 方法和路径 | 输入或结果 |
|---|---|
| `GET /imu/validate/health` | `{"ok":true}`，同时检查 SQLite 可读 |
| `POST /imu/validate/frames` | `application/octet-stream`。1 或 2 个完整 GIM1 数据包。同一 16 位十六进制 session，每手每请求最多 20 帧。事务写入后返回 `session`、本次 `left_count`/`right_count` 和累计 `left_total`/`right_total`。完全相同的重发返回确认，内容冲突返回 409 |
| `POST /imu/validate/stop` | JSON `session` 和 `left_stop_us`。写入后立即返回 `session` 和 `server_stop_rx_us`，后者是服务器开始处理首个 STOP 请求时的 Unix 微秒字符串。相同 STOP 重试返回原时间戳 |
| `POST /imu/validate/finish` | JSON `session`、`left_first_seq`、`left_last_seq`、`right_first_seq`、`right_last_seq`，区间含首尾。`0/0` 表示此手无预期帧。网关可附 `capture_error`。两手预期序号连续、采样时隙为 20 ms 且有共同帧、收到 STOP 且网关未报错时返回 `status=complete`，其余为 `incomplete`。重复提交相同内容返回原结果 |
| `GET /imu/validate/session?session=<id>` | 当前状态、双手已收帧数和 STOP 时间。归档后还返回首末序号、缺号范围、额外帧统计、采样时隙配对诊断和 `server_finish_rx_us` |
| `GET /imu/validate/export.csv?session=<id>` | 左右手各自的原始 69 个 int16 值、采样和同步元数据、这帧最初抵达时的服务器时间。已归档、损失部分帧和仍录制中的记录均可导出 |

`stop` 确认服务器已收到停录指令。停录后仍可提交末帧，`finish` 确认归档。服务器和手套时间使用不同基准，用手套同一计时器记录的按键时间与 ACK 到达时间相减得到停录往返时长。序号完整性与左右手时隙配对分别保存在归档结果。有效位随原始帧保存，右手手背无效仅影响传感器诊断。
