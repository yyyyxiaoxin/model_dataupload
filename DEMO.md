# 无电脑演示

三块板连接同一手机热点。左手 GPIO4 按一次开始，再按结束。GPIO5 选择单词（50 词）或长句（连续手语）。GPIO6 在手语与中英口译之间切换。默认手语单词模式。眼镜负责讯飞转写，左手收到文本后请求服务器翻译和合成。录音等待上限 45 秒。请等眼镜显示录音后再说话，每次说一个短句，转写结果须短于 232 个 UTF-8 字节。长句手语是单次连续动作。

左手音量默认 12%，手机作为热点并开启设备接收时可用设备页的音量卡片调整。静音为 0。调整结束后等待一秒再断电。只接受当前热点网关从 UDP 48150 发到预览端口、匹配当前预览会话的音量设置。

## 编译和配对

使用 main 的默认 Demo 构建。复制 main/test_config.example.h 为 main/test_config.h，配置 HTTPS 网关根地址（含 /glove-model 前缀，不带末尾斜杠）、设备令牌、眼镜 STA 地址 DEMO_GLASS_MAC。为这一对设备生成独立的 16 个随机字节，以 C 数组初始化器定义 DEMO_RADIO_KEY。眼镜的 project_secrets.h 必须设置同样的密钥和左手 STA 地址。不要提交这两个私有文件。右手协议保持不变。

## 服务依赖

已有手语服务须支持 /trial/api/mode、/capture/* 和设备令牌校验。把 deploy/demo_voice.py 放到服务端 backend 包内，在 create_app 中导入 backend.demo_voice 并调用 demo_voice.install(app)。保留 /capture/ 鉴权中间件和 GLOVE_DEVICE_TOKEN。该接口只接受已鉴权的 POST，正文首字节 S 表示合成，T 表示先翻译，随后是 UTF-8 文本，返回 16 kHz 单声道 PCM16LE。

GLOVE_VOICE_ROOT 指向语音服务目录，需有 wss.key、Argos 1.9 的 translate-zh_en-1_9 和 translate-en_zh-1_9 模型目录。安装 numpy、scipy、ctranslate2、sentencepiece、websockets 15 以上。启动本机 17864 的 CosyVoice 服务和手语网关。模型选择是服务端同一对设备共享的状态，请勿同时从手机或网页修改。

串口 921600 输入 keys 查询状态，eyecheck 验证眼镜无线应答，speechcheck 使用固定短句验证翻译和合成，不打开麦克风、不播放。可用 stream off 关闭高速数据打印。采集使用 collection 分支。

## 1.3.18 手机端与按键反馈

手套设备页可查看当前模式、手语类型和音色。功能配置里可调整左手音量和音色，0% 同时关闭提示音。GPIO4 升调表示开始，降调表示结束。口译连接时先短响一次，听到升调后说话。GPIO5 高音一声单词、两声长句，GPIO6 低音一声手语、两声口译。连续两个更低的音提示启动失败或未获取有效转写。

状态沿用 UDP 48150，GCL1 后跟 UTF-8 JSON。音量、音色和模拟按键分别通过 GVS1、GVT1、GVK1 加 16 字节预览会话及 1 字节参数返回。只在受信任的个人热点上使用。音色 0 为千夏，1 为 ESP 本地。手语中文结果可直接在本地合成。中英文翻译仍需联网，英文译文自动使用千夏。

新版 /capture/speech 使用小写 s、t、l 分别表示合成、翻译并合成、翻译且优先本地中文。响应前两个字节为小端 JSON 长度，随后为 JSON 和可选 PCM。部署时需同步更新 deploy/demo_voice.py，保留旧版大写请求。服务端首包从发送 TTS 请求到收到第一块 PCM，合成耗时含首包；板端往返包含翻译、合成和整段音频传输。停录至开始播报计到开始交给 I²S，不是麦克风实测声压起点。ESP 本地边合成边播放，各段时间不能直接相加。
