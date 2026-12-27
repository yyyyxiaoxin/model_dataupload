演示版默认开启 GLOVE_DEMO。左手 GPIO4 启停云端翻译，右手通过 ESP-NOW 发送数据，左手接收文字并播报。在 main/test_config.h 中配置 TEST_SERVER_URL 和 TEST_TOKEN。若使用眼镜，在 DEMO_GLASS_MAC 中填写眼镜的 Wi-Fi STA 地址（六个十六进制字节），眼镜端也要配置左手地址。零地址仅使用双手。带眼镜的请求需要云端 /capture/finish 支持 GHD1 前缀。新增 20 词模式可使用头部数据，50 词及连续句模式使用双手。

使用 ESP-IDF 6.1。先复制 main/test_config.example.h 为 main/test_config.h，然后在工程根目录运行以下命令。串口号请按本机分配调整。

```powershell
.\build_flash.ps1 -Hand left -Port COM15 -BuildOnly
.\build_flash.ps1 -Hand right -Port COM24 -BuildOnly
```

移除 -BuildOnly 可执行完整烧录。以下为历次版本及调试说明，按键和运行模式以本节为准。

<details>
<summary>历史版本记录（旧按键和串口仅供参考）</summary>

# 手语手套云端演示固件（真实IMU）

本版本从oldHardware导入两条I2C总线、10颗指节IMU、手背ICM20948、ESP-NOW同步与录制控制；不再发送公式模拟数据。

- 当前串口为左手 COM24、右手 COM15。编译时分别使用 `-Hand left` 和 `-Hand right`。
- 两只手连接同一WiFi。右手沿用原ESP-NOW链路把真实帧发给左手，左手网关向阿里云公网入口上传两路，由AutoDL识词和组句；不要求电脑开机或与电脑同一局域网。
- 左手GPIO5按键：接GND，内部上拉；60ms消抖。按一下开始，再按一下结束。上电不自动录制。
- 每次开始生成新共享 session。做完整句后再次按左手键停录。连续录制约 12 秒后，固件会自动停录。
- 持续50Hz采样优先级6；HTTP与本地结果播放在优先级2网络任务中执行。
- GPIO5开始前需右手ESP-NOW在线。开机后等约15秒使WiFi、传感器与时钟同步稳定。
- 录制结束后右手通过 ESP-NOW 回报本次首末序号。左手按缺失序号请求补发，收到完整连续的右手帧后封存。300 ms 的截止时间用于报告回执超时或序列缺帧。推理仍按共同时隙裁去两端不配对帧。
- 服务端/config给出的特征顺序与原始计数保持一致；本次量程变更及模型适配要求见文末，轴方向不变。
- 采集成功不等于硬件健康；invalid、冻结、同步误差等由后端明确拒绝。

## 云端地址与配置（2026-11-29，r9）

成都公网入口为 `https://8.137.118.133`，由阿里云 Nginx 通过隧道转发到 AutoDL 上的 TCN＋Qwen 服务。

### r12 正式推理模式

默认构建使用 AutoDL 模型服务的 `/capture/binary` 与 `/capture/finish`。前者在录制时上传双手数据，后者带上末批帧和双手首末序号，服务端检查序号连续性和 20 ms 时隙，然后直接推理。服务端在 `/root/autodl-tmp/glove/runs/recordings` 中保存完整原始二进制 `transport.gim1` 和覆盖范围，原来的推理归档也会保存。

成都入口使用自签名证书。将私有 `main/test_config.h` 中的 `TEST_SERVER_URL` 填为 `https://8.137.118.133`，构建时会为左手固件自动内置 `certs/chengdu-server.pem`。香港入口 `https://yeyouzzz.cn/glove-model` 使用 ESP-IDF 公共信任库。AutoDL 开机后运行 `bash ~/autodl-tmp/glove/start_glove.sh`，确认服务就绪。

串口日志中，`MODEL_SUBMIT` 记录停录到提交和服务响应时间，`MODEL_TEXT` 记录停录到返回文字，`MODEL_AUDIO` 记录停录到首块音频写入 I²S。计时从消抖后的停录开始。音频日志测到 I²S 提交时刻，实听还需要扬声器出声确认。缺帧、内容冲突或错位均报错并停止推理。

下载同一会话的 AutoDL `transport.gim1` 后，用 `python tools/imu_ab_capture.py compare imu_captures/实际会话号 --gim1 transport.gim1` 逐帧核对板端串口数据与服务端原始归档。
两只手仍需连接相同Wi-Fi，保持ESP-NOW通信；只要Wi-Fi可以联网，就不必与电脑处在同一局域网。

首次解压后，复制 `main/test_config.example.h` 为 `main/test_config.h`，填写：

- `TEST_SERVER_URL`：r12 正式固件填写模型服务的 HTTPS 入口。原公网 HTTP 地址可检查公开的 `/ready`。
- `TEST_TOKEN`：向项目负责人单独获取访问令牌，并替换模板占位符。令牌不能留空，否则上传/查询返回401。

`main/test_config.h` 是私有配置，不放入Git或交付ZIP。包中不含Wi-Fi密码、访问令牌、SSH密钥或带私密配置的预编译镜像。
网页同样需要访问令牌；`/health`、`/ready`可以先检查云端状态。
完整官方ESP-TTS库/声音文件及cJSON依赖源码已随包提供，不需要下载模型或运行WSL。

## EspBluFi 蓝牙配网

1. 给手套上电，在 EspBluFi 中扫描并连接 `BLUFI-Left`（左手）或 `BLUFI-Right`（右手）。
2. 在设备页面打开 **Configure**（配置）。如果要加密本次蓝牙传输，可先执行 **Negotiate Security**（协商安全）。
3. 模式选 **Station/STA**，输入 2.4 GHz Wi‑Fi 名称和密码，提交后等待连接成功。两只手应使用同一热点，以便 ESP-NOW 使用同一信道。
4. 拿到 IP 后，手套将凭据写入 NVS，下次上电自动连接。串口分别打印 `WIFI_GOT_IP` 和 `BLUFI_WIFI_SAVED`。

更换热点时，在当前手机断开蓝牙后，用另一部手机扫描同一手套并提交新热点。手套会先断开旧 Wi‑Fi 再尝试新热点，新热点连接失败时会尝试恢复最后一次保存的 Wi‑Fi。

从硬编码 Wi‑Fi 的旧固件升级后，请为每只手套配网一次。

## 编译烧录

在WindowsPowerShell运行：

```powershell
.\build_flash.ps1 -Hand left -Port COM24
.\build_flash.ps1 -Hand right -Port COM15
```

优先在已经初始化的ESP-IDF 6.1 PowerShell终端运行；脚本会使用当前终端的IDF_PATH、IDF_PYTHON_ENV_PATH与工具链。仅本机未初始化时，才回退到D盘既有安装。其他电脑不需要照搬本机D盘路径。
使用独立build_left/build_right和sdkconfig.left/sdkconfig.right，避免左右手身份串包。

成都左手固件使用独立构建目录和 TCP 接收配置。右手沿用 ESP-NOW 固件。

```powershell
idf.py -B build_left_chengdu -DIDF_TARGET=esp32s3 -DGLOVE_HAND=left -DSDKCONFIG=build_left_chengdu/sdkconfig '-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.chengdu.defaults' -DGLOVE_MODEL_CA_FILE="$PWD/certs/chengdu-server.pem" build
idf.py -B build_left_chengdu -p COM11 flash
```

## 串口与轻量云端对照

验证固件在录制期间由左手网关上传双手 GIM1 原始帧，停录后发出 STOP，并补传尚未确认的帧。服务端持久保存 STOP 后立即回执，在预期帧齐全且 20 ms 时隙有效后确认归档。验证版使用 `https://yeyouzzz.cn/imu/validate/`，归档后结束该会话。

在私有 `main/test_config.h` 中配置验证服务的 `GLOVE_VALIDATION_TOKEN`。关闭 EspCollector 或释放两路串口，然后烧录两个验证固件。已烧录时可直接运行采集脚本。

```powershell
.\build_flash.ps1 -ValidateCapture -Hand left -Port COM24
.\build_flash.ps1 -ValidateCapture -Hand right -Port COM15
python tools/imu_ab_capture.py live
```

等待两手连到同一个热点并完成同步，按一次左手 GPIO5 开始，录制约 2～4 秒后再按一次停止。脚本按共享 session 和两手首末序号，在 `imu_captures/<session>/` 保存 `local.csv` 和 `session.json`。保持采集脚本运行，等云端回执到达后补写时间。

在另一终端读取私有令牌并获取同会话的云端数据。

```powershell
$tokenLine = Select-String -LiteralPath main/test_config.h -Pattern '^#define GLOVE_VALIDATION_TOKEN "([^"]+)"$'
$env:GLOVE_VALIDATION_TOKEN = $tokenLine.Matches[0].Groups[1].Value
python tools/imu_ab_capture.py compare imu_captures/实际会话号 --server
```

比较命令保存 `cloud.csv` 和 `cloud_session.json`，并核对每手原始序号、69 个 int16 值、时间戳和传感器有效位。右手背失效时，仍保存原值和有效标记。

`stop_to_server_receipt_ack_us` 使用左手同一个计时器，起点是消抖后接受停录，终点是左手收到云端 STOP 回执。`stop_to_final_server_ack_us` 还包含末帧排空和归档回执。服务端时间戳以 Unix 微秒记录，可算服务端首末帧、STOP 和归档之间的间隔。两种时钟的绝对值不能直接相减。

## 串口命令（921600）

- `ping`：读取云端health。
- `record`或`toggle`：左手切换录制，等效GPIO5；右手只接受左手控制。
- `play <32位任务ID>`：查询已有任务文字，左手本地合成并播放。
- `speak 你好谢谢你`：左手直接调用板端中文TTS，不调用电脑；调试语音链用。

## 扬声器

左手MAX98357A沿用BCLK=GPIO12、LRCLK=GPIO13、DIN=GPIO14、SD=GPIO15。
当前r7使用乐鑫官方ESP-TTS，小馨small声音库；左手收到UTF-8文字后流式合成16kHz、PCM16LE、单声道，复制到两个I2S时隙播放。服务器不生成或传输WAV。
声音数据单独位于voice_data分区（0x310000，3MiB）；芯片实测16MiB Flash，分区保留原NVS/应用偏移。首次烧录会自动写入声音库，右手不写声音库。
官方引擎、声音定义及数据已随components/esp_tts自包含分发，来源与哈希见SOURCE.json、许可证见LICENSE。
/device/status上报tts_first_pcm_ms（解析开始到首块PCM就绪）、tts_synthesis_ms（解析及各块合成计算时间合计）、tts_playback_ms（包含I2S等待的整段时间），均不是动作到物理首音的延迟。

## 硬件接线

TCA1：I2C0，SDA8/SCL9，下游0～7为前8颗指节IMU。
TCA2：I2C1，SDA10/SCL11，下游0～1为余下2颗指节IMU，2为ICM20948。
源oldHardware目录保持只读；原源码备份保留在../glove_model_test_backup_20261126。

## 2026-11-26 Demo临时降级

用户授权后端临时忽略右手背九轴，原始数据仍留档。模型输入中仅右手背9通道用训练均值代替；其他传感器及同步错误仍拒绝。服务health显示demo_ignore_right_dorsal=true；GLOVE_DEMO_IGNORE_RIGHT_DORSAL=0恢复严格检查。右手背修复前不宣称完整健康识别精度。

## 2026-11-26 上传与页面进度修复（r6）

当前端口：COM8左手、COM9右手。每50帧使用GIM1无损二进制批次上传，保留原始int16、三种时间戳和valid位。原JSON接口仍可用于联调。HTTP客户端复用TCP连接。
固件上报/device/status，手机首页在尚未上传帧时也能显示录制中，并继续显示上传/识别/播放/失败原因。拍摄过短或前一轮仍忙，不再仅靠等待旧任务猜测。
实板两手各约125帧上传耗时约1.0～1.3秒（单人同LAN测试，不包含动作录制、等待末帧和模型处理；网络变化会影响耗时）。

约5秒自动停止时已修复同轮状态快照未刷新导致的卡住问题，自动停止会进入draining/uploading，并释放忙碌标志允许下一次录制。

## 2026-11-27 板端中文TTS（r7）

版本20261127-live-s3tts-r7。COM8左手、COM9右手，GPIO5采集逻辑保持现状；当前源码的传感器量程变更见文末。WPA3 SAE配置支持H2E及Hunting-and-Pecking。后端/config应显示tts_status=esp32_offline_esp_tts，完成文字时audio_status=on_device，左手播放结束上报后为played。

服务端的tts_ms仅用于旧Windows合成记录；新任务的device_audio记录板端计时。右手没有扬声器，也不会创建TTS实例。文字为空、解析失败或I2S写失败时明确返回LOCAL_TTS_FAILED，不伪报播放成功。

## 2026-11-27 EspCollector串口采集（r8）

版本`20261127-live-serial-r8`在两手各自串口持续输出50Hz原始数据，921600/8N1。
EspCollector选择COM8左手、COM9右手，连接后用软件开始/停止保存样本即可，无须按GPIO5。
两手先保持相同WiFi，等待传感器初始化和ESP-NOW时钟同步；无效同步期间不输出DATA行，避免把独立开机时钟混作共同时间。

协议保持EspCollector71列：`[DATA]<scheduled_us/1000>,<left|right>,<69个原始int16整数>`。
前60列为CH0～9六轴，随后CH10六轴，再后3列为磁力计，不做滤波、单位换算、补值或量程修改。
时间戳是两手共有的实际计划采样时隙，不是PC到达时间或独立重置的时间。
每帧附另一行`[FRAME_META]hand,sequence,source_us,aligned_us,scheduled_us,sync_valid,valid_mask,mag_valid,serial_dropped`，保存真实读取时刻与有效位。
EspCollector将附加行作为日志保存，不改变DATA解析；右手背仍可能无效，不能因有串口行就当作传感器健康。

串口格式化/写出放在优先级3的独立任务和32帧队列中，50Hz采集任务只非阻塞拷贝；队列溢出明确报SERIAL_OVERRUN，不补造帧。
默认上电开启，调试命令`stream off`关闭、`stream on`恢复；EspCollector自身不发这些命令。
GPIO5仍用于网页演示上传；要复现自己按键的干扰，可在软件已开始保存后再按GPIO5，确保前后的动作都被采到。

导出训练数据时勾选“原始设备时间”，保留全量帧与来源清单，不用PC重新估计时隙覆盖已有共同时间，不用“仅配对”静默丢弃数据。
标注`worker/v/label/active_hand`并保存原始CSV；无手语背景使用明确标签`__background__`，不要留空、填“家”或使用模型预测当参考。

## 重新打包

运行 `.\package.ps1`，输出为工程上级 `dist/s3_windows_latest.zip`。
打包脚本只收录源码、公开配置模板、依赖和声音数据，排除私有test_config.h、构建目录、Flash镜像和缓存。
可用 `.\build_flash.ps1 -Hand left -BuildOnly` 和 right 对应命令只编译，不访问串口。

## 传感器量程更新（待双手实板及模型联调）

本工程的当前源码已将两只手的 CH0–CH9 MPU6050 从 ±2 g 改为 ±8 g（4096 count/g），CH10 ICM-20948 陀螺仪从 ±500 °/s 改为 ±2000 °/s（16.4 count/(°/s)）；CH10 加速度保持 ±4 g。两手必须重新编译并烧录，旧构建产物不可代表这些配置。

串口 `[DATA]` 和 GIM1 上传仍发送原始 int16 计数，格式、字段顺序及 ESP-NOW 帧结构未改变。相同动作的新旧原始计数不可直接比较：MPU 加速度约缩小为旧版的 1/4，CH10 陀螺仪约缩小为旧版的 1/4。服务器的单位换算、饱和阈值、归一化参数、质量检查和识别模型必须按新量程核对；用旧量程训练的模型不能因固件修改就自动提高识别准确率，通常需要重新采集或重训。若服务端仍按旧量程解释，结果可能更差。

烧录前请分别检查两手配置，并在串口确认 `SENSOR_RANGE` 日志。做静止姿态检查（加速度模长约 1 g），再做目标动作检查原始轴值是否触顶；记录两手的有效通道、同步状态和模型输出。这些验证完成前不宣称识别问题已解决。


### 标定与饱和统计

当前标定版本为 `imu8g-20261219`。左右手 CH0–CH10 共 22 路均使用多姿态实测的三轴加速度零偏、灵敏度和静止陀螺仪零偏。磁力计和手机端的张手归零、抬指对齐需单独处理。换算结果为 m/s² 与 °/s。固件每 250 帧在 `SENSOR_STATUS` 中显示 CH0 标定后的 Z 轴加速度和累计饱和轴次数，录制结束打印 `CAPTURE_SATURATION` 的左右手原始数据饱和轴次数。`imu_get_saturation_count()` 还包括本板滤波输出的 int16 钳位次数；录制统计只计算原始数据。

当前 GIM1 上传及串口 `[DATA]` 仍为原始 int16；标定值仅用于诊断，避免未经模型适配就改变训练输入。此系数只适用于产生它的传感器和装配位置，换板后应重新标定。服务端模型须按 ±8g、±2000dps 新量程适配或重训，才能验证误识别率。

## 手套电量

双手使用 GPIO1、ADC1 曲线校准与 1:1 等值电阻分压，每秒平均 8 次读数。独立的 23 字节 UDP 包发往热点网关 48150，依次为 GBV1、1 字节手别（左 0 右 1）、16 字节 GIM1 预览会话名、2 字节小端毫伏数（0 表示读取失败）。不改变模型输入。电压估算不能替代充电保护。

</details>
