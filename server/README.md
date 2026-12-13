# 91 号考勤服务

第 6 步的本机演示。模拟设备上传打卡记录，管理员在网页查看记录和维护成员名册。服务默认监听本机的 `127.0.0.1:8768`。

2026-12-08 组员回传已独立复核合入，第 6 步本机模拟验收完成。源码和依赖沿用 v2，验证使用独立临时库。 [复核记录与证据](../第6步_合并复核记录.md)

## 打开演示

在 PowerShell 进入当前 `server` 目录。首次运行时准备 Python 3.11 或更新版本的虚拟环境。

```powershell
Set-Location -LiteralPath 'F:\大学文件\人工智能协会文件\人脸打卡考勤\server'
python -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r requirements.txt
.\.venv\Scripts\python.exe -m attendance_server --demo
```

打开 [本机考勤台](http://127.0.0.1:8768/)，演示口令为 `demo-admin`。在「打卡记录」中按日期、成员和设备编号筛选，在「成员名册」中添加、编辑或停用模拟成员。停用后的既有记录仍可查询。

演示数据库位于 `data/demo.sqlite3`，服务重启后保留。演示页面的成员和记录都是测试数据。

## 验收去重

保持服务运行，在另一个 PowerShell 窗口进入同一目录并执行下面的命令。

```powershell
.\.venv\Scripts\python.exe -m attendance_server.demo
```

脚本会打印事件编号，连续上传两次，再查询入库条数。预期依次得到 `accepted`、`duplicate`、`Matching records: 1`。刷新网页，在事件编号一列核对这条记录。每次运行脚本都会生成一个新的测试事件编号。加 `--examples` 可额外生成「已补正」和「待核对」记录。

如果启动服务时使用了 `--port`，运行模拟设备时也要传入同一个端口。

从项目目录运行 `.\server\.venv\Scripts\python.exe -B .\firmware\host-tests\attendance_service_step6.py` 可自动复核登录、名册、三类时间状态、HTML 行数据、筛选、凭据隔离和成员维护。脚本自行启动临时回环服务并清理测试库，不使用现有 `data/demo.sqlite3`。项目已从固定 v2 补入 `模拟事件样例.json`，供回传中的第 7 步模拟命令使用。

## 本阶段接口

| 方法与路径 | 凭据 | 功能 |
| --- | --- | --- |
| `POST /api/v1/device/events` | 设备 Bearer 令牌 | 接收 `{"events": [...]}`，逐条返回 `accepted`、`duplicate` 或 `rejected`。 |
| `GET /api/v1/device/roster` | 设备 Bearer 令牌 | 返回启用成员的编号、姓名和播报读音。 |
| `GET /api/v1/attendance` | 独立查询 Bearer 令牌 | 支持 `from_date`、`to_date`、`user_id`、`device_id`、`event_id` 和 `page`。 |

事件包含 `event_id`、`device_id`、`user_id`、`occurred_at`、`uptime_ms`、`time_state` 和 `type`。设备统一发送 `"type":"attendance"`。记录按「设备编号 + 事件编号」去重。可信发生时间使用带时区的 ISO 8601 字符串。时间状态为 `untrusted` 时允许省略发生时间，网页会显示接收时间并标为待核对。日期筛选按北京时间，开始和结束日期均包含当天。

后续接实机时，普通模式使用独立的 `data/attendance.sqlite3`。启动前配置各自独立的 `ATTENDANCE_ADMIN_PASSWORD`、`ATTENDANCE_QUERY_TOKEN`。如需预设一台设备，同时配置 `ATTENDANCE_DEVICE_ID` 和 `ATTENDANCE_DEVICE_TOKEN`。普通模式用 `.\.venv\Scripts\python.exe -m attendance_server` 启动。正式名单、打卡时段、实机上报和 MyOrgNiz 联调按项目流程处理。

## 服务端 v3 合入（2026-12-08）

已合入设备登记激活、模拟时段分类、人工补录、停用历史和持久删除指令。运行与迁移见 [部署与操作](部署与操作.md)，接口及待实机项见 [联调协议与验收](联调协议与验收.md)。

本次合入不升级现有运行库。新版第一次启动旧库会自动迁移至 user_version=3，请先备份并阅读部署说明。复现演示时先为 ATTENDANCE_DATA_DIR 指定新目录，例如：

```powershell
$env:ATTENDANCE_DATA_DIR = Join-Path $env:TEMP "attendance91-demo-v3"
.\.venv\Scripts\python.exe -m attendance_server --demo
```

在 server 目录用原虚拟环境执行以下两项测试，测试会自行使用临时库：

```powershell
.\.venv\Scripts\python.exe -B -m verification.acceptance
.\.venv\Scripts\python.exe -B -m verification.response_budget
```
