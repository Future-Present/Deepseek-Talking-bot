# DeepSeek 语音对话机器人（ESP32S3）

本项目在 ESP32S3 开发板上实现一个完整的语音对话设备：用户对着麦克风说话，设备把录音数据发送到 DeepSeek 服务处理，最后用扬声器播放回复的语音。

## 一、项目功能

设备的运行流程分为三步：

1. **语音识别**（ASR，Automatic Speech Recognition，自动语音识别）：INMP441 麦克风模块采集用户语音，开发板把录音数据发送到 DeepSeek 的语音识别接口，接口返回识别出的文字。
2. **对话**：开发板把识别出的文字发送到 DeepSeek 大语言模型的对话接口，模型生成回复文字。
3. **语音合成**（TTS，Text To Speech，文字转语音）：开发板把回复文字发送到 DeepSeek 的语音合成接口，接口返回音频数据，开发板通过 MAX98357 功放模块驱动扬声器播放。

三步都通过网络完成，因此设备必须先连接无线网络（WiFi）。

## 二、使用前必须修改的配置

### 1. 填写 DeepSeek 的 API 密钥

打开网络组件的源文件 `components\internet\internet.c`，在文件开头找到宏定义 `INTERNET_API_KEY`，把占位字符串替换为你自己的密钥：

```c
#define INTERNET_API_KEY "sk-xxxx" // 把 sk-xxxx 替换为你在 DeepSeek 开放平台申请的 API 密钥
```

API（Application Programming Interface，应用程序编程接口）密钥是调用 DeepSeek 服务的身份凭证，需要在 DeepSeek 开放平台（platform.deepseek.com）申请。

### 2. 填写无线网络名称和密码

打开无线网络组件的源文件 `components\WIFI\WIFI.c`，在文件开头修改两个宏定义：

```c
#define STA_SSID "xxx"        // 替换为你要连接的无线网络名称，要求全英文
#define STA_PASSWORD "xxxxxx" // 替换为该无线网络的密码，要求全英文
```

## 三、硬件设备与接线

需要以下硬件：

- ESP32S3 开发板一块；
- INMP441 模块一个：数字麦克风，用于采集语音；
- MAX98357 模块一个：数字功率放大器，用于驱动扬声器；
- 扬声器一只：两根引线接在 MAX98357 模块的输出端子上。

两个音频模块都通过 I2S 总线与开发板连接。I2S（Inter-IC Sound，集成电路间音频总线）是一种在芯片之间传输数字音频数据的串行通信协议，需要位时钟、帧时钟、数据线三根信号线。

下表中的 GPIO（General Purpose Input/Output，通用输入输出）编号对应开发板上标注的引脚编号。

### INMP441 麦克风模块接线

| INMP441 引脚 | 接到 ESP32S3 | 说明                                 |
| ------------ | ------------ | ------------------------------------ |
| VDD          | 3.3V         | 电源正极                             |
| GND          | GND          | 电源地                               |
| WS           | GPIO4        | 帧时钟，用于区分左右声道             |
| SCK          | GPIO5        | 位时钟                               |
| SD           | GPIO6        | 串行数据输出，向开发板发送录音数据   |
| L/R          | GND          | 左右声道选择引脚，接地表示选择左声道 |

### MAX98357 功放模块接线

| MAX98357 引脚 | 接到 ESP32S3 | 说明                                   |
| ------------- | ------------ | -------------------------------------- |
| VIN           | 5V           | 电源正极                               |
| GND           | GND          | 电源地                                 |
| DIN           | GPIO7        | 串行数据输入，接收开发板发来的音频数据 |
| BCLK          | GPIO15       | 位时钟                                 |
| LRC           | GPIO16       | 帧时钟，用于区分左右声道               |
