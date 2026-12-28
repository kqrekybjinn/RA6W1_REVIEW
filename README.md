# EK-RA6W1 · MicroClaw

在瑞萨 EK-RA6W1 上实现 Wi-Fi 配网、飞书直连、中文语音唤醒和光伏故障分类。设备在本地识别“小瑞小瑞”，通过 OLED 提示录音状态，联网后调用 DeepSeek 转写问题并选择板端工具。光伏分类使用独立的 INT8 ANN，在 MCU 上完成推理。

## 源码入口

| 模块 | 文件 |
| --- | --- |
| 联网、配网和遥测 | [mc_wifi_probe.c](firmware/microclaw/mc_wifi_probe.c)、[portal.h](firmware/microclaw/portal.h)、[mc_stream.h](firmware/microclaw/mc_stream.h) |
| 本地唤醒和语音识别 | [voice_kws.h](firmware/microclaw/voice_kws.h)、[voice_pattern.h](firmware/microclaw/voice_pattern.h)、[mc_asr.h](firmware/microclaw/mc_asr.h) |
| 飞书与工具调用 | [feishu_board.h](firmware/microclaw/feishu_board.h)、[feishu_tools.h](firmware/microclaw/feishu_tools.h) |
| 光伏模型和测速 | [ann.h](firmware/microclaw/ann.h)、[ann_data.h](firmware/microclaw/ann_data.h)、[mc_bench.h](firmware/microclaw/mc_bench.h) |
| 电源预设与实验性电压控制 | [mc_supply.h](firmware/microclaw/mc_supply.h)、[mc_vtest.h](firmware/microclaw/mc_vtest.h)、[core](firmware/core) |

## 构建

这里提供应用层源码。构建需要 Windows、Python 3、Arm GNU Toolchain 13.3.Rel1，以及已生成并编译过的 FSP 2.2.1 MicroClaw 基础工程 `ra6w1_microclaw_net`。基础工程、SDK、云端服务和个人配置均需另行准备。

1. 在 [build.py](firmware/microclaw/build.py) 中调整 `base`、`arm` 和 `json_dir`。基础工程放在 `base` 下，保留 `Debug` 中的编译和链接参数文件。cJSON 来自瑞萨 Wi-Fi OpenWeatherMap 示例。
2. 在 `base` 下创建 `secrets` 目录。脚本首次构建时生成配网密钥。按需在此目录配置 `mqtt_config.h` 和 `telemetry_config.h`。飞书接入需将固件和绑定脚本中的 `YOUR_FEISHU_APP_ID` 换为自己的应用 ID，并核对 `feishu/board.py` 中的 ELF 和 J-Link 路径。凭据仅在本地配置。
3. 在仓库根目录运行 `python firmware/microclaw/build.py --voice` 构建语音版。需要实验性电压控制时追加 `--buckboost`。

电压控制仅用于特定接线的空载实验，电流设定尚未接入恒流环。烧录前断开功率板输入并等待放电。接入功率板前须独立核对驱动极性、采样标定和故障保护。
