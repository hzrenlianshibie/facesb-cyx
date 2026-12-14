# 91 号人脸识别打卡考勤系统 · 使用、部署与平台接入总指南

本系统由 **独立服务端网页后台（`server/`）** 与 **ESP32-S3 人脸识别终端（`firmware/`）** 组成，支持脱离原开发电脑独立部署到老师电脑或学校/协会服务器，也可直接并入现有网页平台。

---

## 一、目录结构

- `server/`：Python（FastAPI + Uvicorn + SQLite WAL）服务端源码、网页模板、运行启动脚本及 Linux `systemd` 模板
  - `server/启动后台.ps1`：Windows 一键启动脚本（自动建 `.venv`、装依赖、识别本机局域网 IP）
  - `server/start_server.sh`：Linux 启动脚本
  - `server/deploy/`：`systemd` 生产部署模板（`attendance91.service`、`attendance91.env.example`）
  - `server/verification/`：服务端验收、迁移、并发压测与预算校验脚本
- `firmware/`：ESP32-S3 终端 C++ 源码、主机端单元测试、构建脚本、烧录脚本与预编译固件包
  - `firmware/release/`：最新预编译固件压缩包（含 `flash_args`、模型文件、离线中文语音数据包及校验脚本）
  - `firmware/build-camera-trial.py`：主机回归 + ESP-IDF v6.1.1 一键编译打包脚本
  - `firmware/修改板子WiFi与服务器.ps1`：Windows 免装 ESP-IDF 一键串口改 Wi-Fi 与服务器地址脚本
- `项目使用与部署总指南.md`：本说明文档（在最终交付包根目录同步命名为 `README_老师使用与部署指南.md`）

---

## 二、服务端启动与脱离本机部署

### 1. 环境要求
- Python **3.11 或以上**（Windows / Linux 均可）
- 仅依赖 [server/requirements.txt](server/requirements.txt) 中的 7 个常见包（FastAPI、Uvicorn、Jinja2、python-multipart、itsdangerous、tzdata、Pillow），无需额外安装 MySQL/Redis。

### 2. Windows 一键启动（老师本机 / 局域网测试或正式使用）
在 `server/` 目录打开 PowerShell 执行：

```powershell
# 1) 正式 / 局域网模式（自动检测本机局域网 IP 并写入 Host 白名单，提示设置口令）
.\启动后台.ps1

# 或 2) 仅本机演示体验（仅监听 127.0.0.1:8768，公开演示口令 demo-admin）
.\启动后台.ps1 -Demo
```

- 首次运行会自动创建 `server/.venv` 并安装依赖；
- **重要提示**：
  - 管理员口令在正式模式必填。优先读取 `ATTENDANCE_ADMIN_PASSWORD`，其次读取数据目录下的 `admin-password.txt`（UTF-8 单行，默认目录为 `server/data`）。`ATTENDANCE_QUERY_TOKEN`（只读查询令牌）需至少 16 位，并与管理员口令不同。
  - 若使用固定端口（默认 `8768`），请确认系统防火墙允许入站访问 `TCP 8768`（仅局域网或受控网段）。
  - 数据库默认保存在 `server/data/attendance.sqlite3`（可通过环境变量 `ATTENDANCE_DATA_DIR` 或 `-DataDir` 改到独立数据目录）。

### 3. Linux / 服务器生产隔离部署（`systemd` + 反向代理）
模板位于 `server/deploy/`：
1. 创建专用无登录账号 `attendance91`，将 `server/` 部署到 `/opt/attendance91/server`，并在该目录建 `.venv` 安装 `requirements.txt`。
2. 以 `server/deploy/attendance91.env.example` 为底本创建 `/etc/attendance91.env`（权限 `0600`），填入强随机口令、`ATTENDANCE_ALLOWED_HOSTS`（填服务器域名或内网 IP，不含协议和端口）和 `ATTENDANCE_DATA_DIR=/var/lib/attendance91`。
3. 复制 `server/deploy/attendance91.service` 到 `/etc/systemd/system/` 后启动：
   ```bash
   sudo systemctl daemon-reload
   sudo systemctl enable --now attendance91
   sudo systemctl status attendance91
   ```
4. 默认仅监听 `127.0.0.1:8768`，建议前端配合 Nginx / Caddy 提供 HTTPS 访问。

---

## 三、网页端操作指南

登录后台后（默认 `http://<服务器IP>:8768/login`），顶部导航包含 3 个页面：

1. **打卡记录（`/`）**
   - **筛选**：左侧栏可按起止日期（北京时间 UTC+8）、成员、设备编号筛选并分页。
   - **时间状态与分类**：
     - `已校时（synced）`：板子联网校准时钟后的实时打卡；
     - `已补正（backfilled）`：板子开机先断网打卡、同一次开机连网后自动按开机锚点换算成准确北京时间的补传记录；
     - `待核对（untrusted）`：全程未联网即断电重启导致的无锚点记录，页面以接收时间展示并标黄提醒核对。
     - 分类依次为 `签到`、`签退`、`时段外`、`待核对`；来源分为 `设备上报` 与 `人工补录`。
   - **人工补录**：列表上方表单选择发生时间（北京时间）和启用成员，点击「补录记录」即可保存并高亮定位该条记录。

2. **成员名册（`/members`）**
   - **添加 / 编辑成员**：输入姓名、选择启用/停用状态（切为停用会向终端下发停用/清理指令）。
   - **上传人脸照片（1–10 张多角度）**：
     - 支持手机或电脑一次选择 **1–10 张**照片；**页面已提示建议上传 5 张（正脸平视、微向左转 15°、微向右转 15°、稍抬头/站近、稍低头/退后各 1 张）**，可显著提升识别率与防误识能力。
     - 第 1 张替换终端主模板并清理旧多角度模板，第 2–10 张按序追加为多角度特征。终端下载提特征并回执 `done` 后，服务端会**立即自动删除临时照片**（照片不留库）。
     - 编辑成员姓名或状态时不选新照片，终端原有人脸特征保持不变。
   - **彻底删除成员**：点击行尾「删除」并确认后，永久清除数据库记录并通知终端清除其本地特征。

3. **设备管理（`/devices`）**
   - **终端播报音量（0–100%）**：滑块或数字框保存，终端自动同步并写入板端 NVS 掉电保存。
   - **同成员打卡冷却时间（1–3600 秒）**：默认 `30` 秒，防止同一人站在摄像头前连续重复触发打卡和语音。修改保存后约 1 分钟内（终端轮询/名册同步时）自动生效并写入板端 NVS。
   - **按设备设置签到 / 签退时间段**：分别设置每台设备的签到、签退北京时间窗口（不跨日、两窗不重叠），保存后立即生效。
   - **最近 100 条设备指令与失败日志**：可查看每条删除/传图指令状态；点击「查看失败日志」可打开 `/devices/failure-log` 查看完整失败记录。

---

## 四、ESP32-S3 硬件接线、按钮与配置方法

### 1. 硬件引脚与外设说明
- **主控模组**：ESP32-S3（16 MB Flash / 8 MB OPI PSRAM）
- **摄像头（OV2640，320×240 `RGB565`）**：
  - `XCLK=GPIO15`、`SDA=GPIO4`、`SCL=GPIO5`、`VSYNC=GPIO6`、`HREF=GPIO7`、`PCLK=GPIO13`
  - `D0~D7 = GPIO11, GPIO9, GPIO8, GPIO10, GPIO12, GPIO18, GPIO17, GPIO16`
- **语音功放模块（I2S，如 MAX98357A）**：
  - `BCLK = GPIO42`、`LRC/WS = GPIO41`、`DIN（接板端 DOUT）= GPIO47`
  - 开机自动加载离线中文 TTS 数据包并播报「成员姓名 + 打卡成功」。
- **指示灯**：板载 WS2812 RGB LED（`GPIO48`），识别成功时闪绿灯提示。
- **物理按钮（`BOOT` 按键 / `GPIO0`）**：
  - **短按一下 `BOOT` 按键**：打开（或再次短按关闭）**5 分钟本地管理窗口**（`management=open`）。只有在管理窗口打开期间，才允许通过串口修改 Wi-Fi、修改服务器地址、执行设备绑定激活或现场抓拍录入，超时后自动关闭。

### 2. 把板子切换到老师的新 Wi-Fi 与新服务器（无需重新编译）
将 ESP32-S3 通过 USB 数据线接入电脑后，任选下面一种方式：

#### 方式 A（推荐，老师电脑无需安装 ESP-IDF）：一键脚本配网
在 `firmware/` 目录打开 PowerShell 执行：
```powershell
.\修改板子WiFi与服务器.ps1
```
按屏幕提示依次输入新的 **2.4 GHz Wi-Fi 名称、密码** 与 **新服务器地址**（如 `http://192.168.1.100:8768` 或 `https://portal.example.edu/attendance`），脚本会自动识别 `COM` 口、下发并保存配置，并回显最终联机状态。

#### 方式 B：直接通过串口监视器敲命令
打开任意串口工具（波特率 `115200`；或 ESP-IDF 串口监视器）：

1. 按一下板子上的 **`BOOT` 按钮**（或在串口输入 `cam-wifi-open`）开启 5 分钟管理窗口。
2. 设置新 Wi-Fi（**仅支持 2.4 GHz 频段**）：
   ```text
   cam-set-wifi <WiFi名称> <WiFi密码>
   ```
   > 开放无密码网络可省略密码；连上后自动写入板端 NVS 掉电保存。
3. 设置新服务端地址（支持内网 `http://` 和公网 `https://`，支持反向代理子路径）：
   ```text
   cam-set-server http://<新服务器IP>:8768
   ```
   > 若服务端挂在已有域名子路径，例如 `https://portal.example.edu/attendance`，直接填该前缀即可，结尾不加 `/`。板子会自动保存并在下次启动继续生效。
4. （可选，使用新服务器数据库新建设备编号时）：
   - 在新网页后台「设备管理」登记新设备编号（或使用环境变量 `ATTENDANCE_DEVICE_ID` / `ATTENDANCE_DEVICE_TOKEN` 预置）。
   - 如果采用管理员页面生成的六位一次性绑定码，在串口执行：
     ```text
     cam-activate <设备编号> <绑定码>
     ```
5. 输入 `cam-wifi-close` 关闭管理窗口（或等待 5 分钟自动关闭）。

### 3. 常用串口维护命令速查
- `cam-status`：查看在线状态、当前服务器 URL、队列剩余/待传数、LED/语音状态、当前所有成员键位与是否已录特征（`enrolled=1`）
- `cam-wifi-open` / `cam-wifi-close`：手动开关 5 分钟管理窗口
- `cam-pause` / `cam-auto`：暂停 / 恢复自动刷脸识别
- `cam-enroll <member_key>`：在镜头前**仅站 1 人**时抓拍第 1 张板载正脸主模板（会清空该成员旧的多角度模板）
- `cam-add-angle <member_key>`：在主模板基础上继续追加第 2–10 张不同角度模板（**推荐正脸 + 微左 + 微右 + 稍抬头/近 + 稍低头/远共 5 张**）
- `cam-clear-gallery`：清空所有成员的附加角度模板（`-g1~-g9`），保留主模板

### 4. 如何重新烧录或重新编译固件
- **直接烧录已编译好的预置包**：
  - 解压 `firmware/release/camera-mfn-local-network-20261211-070247.zip` 到 `firmware/release/camera-mfn-local-network-20261211-070247/` 后，进入该目录执行 `esptool`（任意电脑安装 Python + `pip install esptool` 即可，无需完整 ESP-IDF）：
    ```powershell
    esptool --chip esp32s3 -p COM3 -b 460800 write-flash @flash_args
    ```
  - 如在已安装 ESP-IDF v6.1.1 的开发机上，也可运行 [firmware/flash-and-monitor.ps1](firmware/flash-and-monitor.ps1)（`-Port COM3`）。
- **修改默认网络参数后重新编译打包**（需本机有 ESP-IDF v6.1.1）：
  参照 [firmware/sdkconfig.camera.network.example](firmware/sdkconfig.camera.network.example) 填写网络配置，运行：
  ```powershell
  python -B .\firmware\build-camera-trial.py --network-config <你的配置文件>
  ```

---

## 五、平台接入与整套网页嵌入预留接口说明

针对「后续如何把整套考勤系统（包含完整网页端）并入老师/学校已有平台」的需求，系统已预留好 **3 种渐进式接入方式**：

### 方式 1：反向代理子路径挂载整套网页（最推荐，无跨域问题）
服务端已内置 **`ATTENDANCE_ROOT_PATH`**（或 CLI `--root-path`）与 **`ATTENDANCE_PROXY_HEADERS=true`** 支持。假设已有平台在 `https://portal.example.edu`，想把考勤后台整个挂到 **`https://portal.example.edu/attendance/`** 下：

1. 启动考勤服务时配置：
   ```env
   ATTENDANCE_ALLOWED_HOSTS=localhost,127.0.0.1,portal.example.edu
   ATTENDANCE_ROOT_PATH=/attendance
   ATTENDANCE_PROXY_HEADERS=true
   ```
2. 在已有平台前置 Nginx 添加反向代理块：
   ```nginx
   location = /attendance {
       return 301 /attendance/;
   }

   location /attendance/ {
       proxy_pass http://127.0.0.1:8768/;
       proxy_set_header Host $host;
       proxy_set_header X-Real-IP $remote_addr;
       proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
       proxy_set_header X-Forwarded-Proto $scheme;
       client_max_body_size 100M; # 支持一次上传 1-10 张人脸照片
   }
   ```
3. 生效后，所有内部链接、静态资源、表单提交、303 跳转都会自动走 `/attendance/...`（包括登录、打卡记录、人工补录、成员多图录入、设备设置全套页面），无需修改业务代码。

### 方式 2：独立域名/端口 + `<iframe>` 直接嵌入网页
- 服务端未开启 `X-Frame-Options: DENY` 限制；将考勤服务部署在独立子域名（如 `https://attendance.example.edu/`）或同一主机端口后，已有平台菜单页可直接通过 `<iframe src="https://attendance.example.edu/" ...>` 嵌入整套考勤网页控制台。
- （注：若使用单点登录免输考勤口令，只需在 [server/attendance_server/app.py](server/attendance_server/app.py) 的 `require_admin` / `/login` 处对接平台签发的验证票据并设置 `request.session["admin"] = True` 即可，数据库与设备协议零改动。）

### 方式 3：API 接口对接清单

| 分类 | 方法与路径 | 认证方式 | 用途说明 |
| --- | --- | --- | --- |
| 运维探针 | `GET /healthz` | 无 | 返回 `{"status":"ok"}`，供平台网关/容器/Nginx 健康检查 |
| 平台查询 | `GET /api/v1/attendance` | `Bearer <ATTENDANCE_QUERY_TOKEN>` | 只读查询打卡记录，支持 `from_date`、`to_date`、`user_id`、`device_id`、`event_id`、`page`，返回 JSON（含时间状态与时段分类） |
| 网页后台 | `GET/POST /login`、`/`、`/manual`、`/members`、`/members/delete`、`/members/deactivate`、`/devices`、`/devices/volume`、`/devices/cooldown`、`/devices/schedule`、`/devices/failure-log` | 管理员 Cookie 会话 + 表单 `csrf` | 整套管理后台网页及表单操作入口（挂载子路径时统一加 `ATTENDANCE_ROOT_PATH` 前缀） |
| 设备通信 | `POST /api/v1/device/activate` | JSON 一次性绑定码 | 激活绑定设备并返回独立设备 `Bearer` 令牌 |
| 设备通信 | `GET /api/v1/device/roster` | `Bearer <设备令牌>` | 拉取启用成员名单、播报音量、打卡冷却时间（秒） |
| 设备通信 | `GET /api/v1/device/commands` | `Bearer <设备令牌>` | 拉取待处理指令（删成员 / 传图录入 / 多角度传图）、`server_time`、音量与冷却配置 |
| 设备通信 | `GET /api/v1/device/enroll-photo/{command_id}` | `Bearer <设备令牌>` | 下载已缩放的临时人脸 JPEG 供板端提特征 |
| 设备通信 | `POST /api/v1/device/commands/ack` | `Bearer <设备令牌>` | 回执指令 `done`/`retry`；`done` 后服务端立刻删除临时照片 |
| 设备通信 | `POST /api/v1/device/events` | `Bearer <设备令牌>` | 批量上传设备打卡事件（1–100 条，自动按 `device_id + event_id` 去重并返回回执与服务器时间） |
## 手机配网、网页绑定与成员自助录入

### 给已有板子更新一次固件

旧版固件没有手机配网入口。先备份并同步板上旧记录，然后用常规更新方式烧录新版相机固件，保留数据分区。新版装好后，日常配网与重新绑定使用手机和 BOOT 按键。

构建给现场用的固件时，在仓库外准备一份单行文本，填写该设备独用的 8–63 位热点密码。按固件工具链说明初始化环境，在项目根目录执行：

```powershell
python firmware/build-camera-trial.py --setup-password-file 'C:\attendance-private\setup-password.txt'
```

热点密码会编入该设备的固件，构建产物和密码文件只交给现场管理员。没有传入密码文件时，固件仍可正常打卡，但手机热点功能关闭。现场 Wi-Fi 密码和正式服务器地址由管理员在设备设置页输入。

### 用手机配网并绑定

1. 在正式后台「设备管理」登记设备或为已有设备重发绑定码。记录设备编号和六位绑定码，保留开头的 0。连续输错五次后需重发。

   删除设备会撤销原绑定和未完成的设备指令，保留历史打卡记录。同一编号可重新登记并绑定。
2. 正常启动板子后长按 BOOT 约 2 秒。手机连接 `Attendance-91-XXXX` 热点，输入构建时设置的热点密码，打开 `http://192.168.4.1/`。
3. 填写现场 2.4 GHz Wi-Fi 并试连。热点可能因信道切换短暂断开。手机重新连上热点后，确认页面显示 Wi-Fi 已保存或已连接。
4. 填写板子通过现场网络可达的后台地址（如有反向代理子路径要一并填写）、设备编号和绑定码。成功后板子自动重启，热点关闭。回到后台确认设备已激活，再用一条模拟打卡验证上报。

管理窗口默认五分钟，再次长按 BOOT 也可关闭。若换服务器或设备编号时设备还有待上传记录，先在原后台同步旧记录。原服务器确实不可用时，先安排保全旧数据。

### 让成员自行提交

管理员打开「成员名册 → 邀请成员自行录入」，选一台已激活终端，为每位成员生成一个独立链接，通过私下渠道发给该成员。链接 24 小时有效，成功提交后作废。成员无需管理员账号，在手机页面填写姓名并上传一张清晰的单人正脸照片。成员编号由服务自动分配，照片通过原有录入任务发往选定终端。提交成功后，管理员在名册核对成员和设备实际录入状态。

对成员发布的访问地址使用 HTTPS。邀请链接包含一次性凭据，请勿公开转发。旧数据库首次运行新版服务时会自动建立邀请表，原名册和考勤记录沿用。
