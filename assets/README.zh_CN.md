<p align="right">
  <strong>简体中文</strong> · <a href="README.md">English</a>
</p>

# 资源目录（Assets）

本目录集中存放可复用的资源（字库、图片、音乐、电池参数等），按资源类型分子目录管理。每个资源放在其类型对应的子目录，并记录放置路径、命名方式、集成方式与来源/许可。二进制资源（字体、图片、音频）不属于纯 markdown 文档，请勿与文档混放。涉及版权/授权的资源需注明来源与许可。

## 字库（fonts）

可复用的字库文件与生成的字库源码放在 `fonts/`。

- 命名要能反映字族、字重、字级与格式。
- 记录来源、许可、字符范围、转换命令与目标放置路径。
- 添加字库前评估 Flash 与内部 RAM 影响；ESP32-C3 无 PSRAM。
- 不提交许可不允许分发的字库。

| 文件 | 说明 |
| --- | --- |
| [`fonts/NotoSansSC_400Regular.ttf`](fonts/NotoSansSC_400Regular.ttf) | 源字体：Noto Sans SC，Regular 400，TTF。来源：npm 包 `@expo-google-fonts/noto-sans-sc` v0.4.4（`package/400Regular/NotoSansSC_400Regular.ttf`），经 registry.npmmirror.com 获取。许可：SIL Open Font License 1.1（允许分发）。作为证件卡应用子集字库的 CJK 字形来源。 |
| [`fonts/app_font_16.c`](fonts/app_font_16.c) | 生成的 LVGL 字库源码：16 px，4 bpp，不压缩。字符清单：可打印 ASCII `0x20-0x7E`，加上 GB2312 区 01-09（中文标点与符号）与区 16-55（一级汉字），共 4437 个码点。扩容后的清单覆盖用户在配网页编辑的昵称与个性化说明文本；固定 UI 文案另有 `main/card_app.c` 启动时的字形覆盖自检兜底。经 `main/CMakeLists.txt` 的 `target_sources` 编入 `main` 组件。 |
| [`fonts/app_font_24.c`](fonts/app_font_24.c) | 生成的 LVGL 字库源码：24 px，4 bpp，不压缩。清单与 `app_font_16.c` 相同。用于时钟显示与持卡人姓名。 |

重新生成命令（在仓库根目录运行；需要 `lv_font_conv` ≥ 1.5，通过 `npm install -g lv_font_conv` 安装；`SYM` 为提取出的字符清单，当前保存在提取步骤产出的 `build/font_symbols.txt`）：

```bash
SYM="$(cat build/font_symbols.txt)"
for size in 16 24; do
  lv_font_conv \
    --font assets/fonts/NotoSansSC_400Regular.ttf \
    --range 0x20-0x7E --symbols "$SYM" \
    --size "$size" --bpp 4 --format lvgl --no-compress \
    --lv-font-name "app_font_${size}" --lv-include lvgl.h \
    --output "assets/fonts/app_font_${size}.c"
done
```

字符清单为 GB2312 区 01-09、区 16-55（一级汉字）与可打印 ASCII，用 Python 从编码表生成并保存到 `build/font_symbols.txt`。该固定超集可显示配网页提交的任意昵称与个性化说明，无需按文本重新生成。固定 UI 文案变更时，证件卡应用启动时的字形覆盖自检仍会把缺失码点以 `U+XXXX` 记入日志；若新文案超出 GB2312 一级字库范围，需扩展 Python 提取步骤。

## 图片（images）

可复用的源图与生成的显示资产放在 `images/`。

| 文件 | 尺寸与格式 | 用途与来源 |
| --- | --- | --- |
| [`images/home.jpg`](images/home.jpg) | 3840 × 2160，JPEG | 嵌入中英文项目 README 的产品主图，突出 AI Passport 产品形象与开放、人人可创作的理念。 |
| [`images/readme-hardware-specs.png`](images/readme-hardware-specs.png) | 2172 × 724，PNG RGBA | 保留为可选技术参考图，不再用于首页主视觉。于 2026-09-17 使用内置图像生成工具为本仓库生成；已根据文档中的硬件能力契约核对图中的六项标签与参数。 |
| [`images/logo-wordmark.png`](images/logo-wordmark.png) | 1648 × 336，PNG RGBA | 从仓库原始 `images/logo.png` 中精确裁切并去除背景的黑色字标；用于中英文项目 README 的浅色主题。 |
| [`images/logo-wordmark-dark.png`](images/logo-wordmark-dark.png) | 1648 × 336，PNG RGBA | 提取字标的白色版本；README 使用 `<picture>` 在 GitHub 深色主题下显示。 |

- 使用描述性命名，并记录尺寸、像素格式、转换步骤与目标路径。
- 优先采用适合 240 × 320 RGB565 显示的格式，并纳入 Flash 与内部 RAM 考量。
- 许可允许时保留可编辑源文件，并记录来源与许可。
- 图片中不得包含设备二维码秘密、凭证或个人数据。

## 音乐与音效（music）

可复用的音乐与音效源码放在 `music/`。

- 记录来源、许可、采样率、位深、声道、转换命令与目标路径。
- 与当前 BSP 音频路径匹配时优先采用 16 kHz、16 位单声道 PCM。
- 嵌入音频前评估 Flash 与内部 RAM 成本；长录音应流式或分块。
- 无再分发许可不提交媒体文件。

## 电池参数（battery）

[`battery/wanli-500mah-profile2-xil40x-20261020.txt`](battery/wanli-500mah-profile2-xil40x-20261020.txt)
保存万锂新能源 500 mAh 电芯的 CW2017 参数（profile2、XIL40X、2026-10-20）。
该文件是项目提供的 `喜梨_智能工卡_万锂新能源500mAh_profile2_XIL40X_20261020.txt`
的原样副本，按维护者要求保留用于本次固件更新；原文件没有附带单独的许可说明。

格式为 80 行两位十六进制数字，每行一个字节，按寄存器顺序排列。
BSP 在 `components/bsp/src/bsp_battery.c` 中嵌入这 80 字节，主机检查会验证
源文件及数组内容完全一致。文本文件 SHA-256：
`7ea96eba4634f4495a37c25ffacd54c1deaa0693b162c892d671a2ba68460919`。
解码后 80 字节 SHA-256：
`fa7365671093ef449c5bdcfb4adb279e3d275f888109f50b6b2f21e9b96220d5`。
这是电量计参数，不是充电配置，也不能通用于所有 500 mAh 电芯；详见
[硬件指南](../docs/hardware-design/AI_HARDWARE_DEVELOPMENT_GUIDE.zh_CN.md#9-cw2017-电池计)。
