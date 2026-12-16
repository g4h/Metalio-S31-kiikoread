# Anki&Read · Metalio S31

基于开源 kiikoread 为 **Metalio E-INK4 Plus / 无名4.7** 深度定制的阅读与离线背单词系统，源码公开。本仓库面向 **ESP32-S31、V1.5、34Pin E0470A14-AF** 设备（底层仍保留 `Kiikoread_Metalio_S31` 标识以直接兼容原版 TF 卡升级），并非 Metalio 官方固件。

[English](README.en.md) · [官网刷机](https://burner.cloudzao.com/zh/registry)

## 当前版本特性（v1.0.2）

基于上游 `wegooo-cell/Metalio-S31-kiikoread` 定制增强，新增离线 Anki 背单词、MOBI/AZW3 电子书支持、硬件级 BQ27220 电量计、多维度续航优化与现代卡片风 UI 重构：

- **现代卡片风全套 UI 重构**：
  - 首页、纯文字书架、Anki 背单词、系统设置统一升级为 `16~24px` 圆角 2px 描边卡片 + 高对比度胶囊徽章与实黑主按钮；纯文字书架新增格式标签与进度条，并跳过慢速封面擦屏以实现秒开。

- **离线 Anki 背单词（`app_anki`）**：
  - **首页直达与多词库选择**：首页左下角新增背单词入口，词库页支持自动扫描 `/sdcard/anki` 与 `/sdcard`、快捷继续上次词库，并显示每个词库的 `总词数 / 已学 / 待复`。
  - **FSRS-4.5 与 SM-2 双记忆算法**：默认启用 FSRS-4.5（支持设定目标留存率 `85% / 90% / 95%`），也可在牌组设置中切回经典 SM-2；内置分钟级学习步骤（默认 `2分 / 15分`，支持 `2分 / 8分 / 20分`、`5分 / 30分`、`立即复习`）及 30 分钟提前学习（Learn Ahead）；按北京时间（UTC+8）00:00 跨天，完成页支持查看剩余未学新词并一键「继续加学 20 词」，读卡失败独立提示并支持重试；锁屏休眠前自动释放词库句柄、唤醒及读卡/播音时自动重开自愈，避免 TF 卡休眠卸载导致读卡失败。
  - **大字号、2×2 评分与清晰交互**：正面单词字号放大至 `104px`（自动适配宽度），增大「显示答案」方框（仅点方框内显示答案，点方框外播放单词发音）；释义与例句大幅加粗放大，单卡支持最多 `4096` 字节释义与 `1024` 字节例句并自动分页（核心中文释义 `52px`，扩展词典与例句 `42px`），可通过滑屏、左右点按、侧边翻页键及底部电容键翻页；左上角返回图标放大至 `72px`；背面支持 **2×2 宫格 / 1×4 竖列** 评分卡片布局切换（4 键统一白底黑框，间隔时间显示在按钮上方）。
  - **S31 离线单词发音**：通过 ESP32-S31 UART1 + I2S0 + NS4150B 功放解码播放词库内置 16 kHz IMA-ADPCM 语音，支持自动朗读、侧边音量键调节（`0~100%`）；右上角显示 **声音 X%**，点击按 `25%` 步进仅调整音量（不触发朗读），设置内支持一键静音。
  - **撤销、设置与学习统计**：顶部工具栏支持多步撤销（Undo）、查看今日学习与掌握分布/7日复习预测统计页，以及自定义底部三颗电容键模式（默认 `返回/翻页`，可切换为 `显示答案 + 重来/良好/简单`，对应左键=重来 Again、中键=良好 Good、右键=简单 Easy）。
  - **词库转换工具**：使用 [tools/apkg_to_kiiko.py](tools/apkg_to_kiiko.py) 将 `.apkg` 转为 `.kanki` 后放入 TF 卡 `/anki/` 目录即可离线学习（详情见下方词库制作说明；请勿上传受版权保护的第三方词库）。
- **新增 MOBI / AZW3 / AZW 格式支持**：
  - 原生支持无 DRM 的 `.mobi`、`.azw3`、`.azw` 电子书解析，完整打通书架扫描、目录导航、封面提取、文件管理打开、Wi-Fi 传书及异常中断恢复。
- **高精度电量显示与电源/锁屏改进**：
  - **硬件级 BQ27220 CEDV 电量计**：切换为芯片内置 CEDV 硬件电量算法（按 4.4V / 2000mAh 电芯配置），改善 20% 以下低电量段掉电与百分比跳变问题。
  - **多维度续航优化**：启用 ESP-IDF DFS 动态调频（`40–320 MHz`）、放宽空闲触控/PMU/后台 SD 卡轮询频率；时钟锁屏在夜间（`00:00–07:00`）或锁屏待机 30 分钟后自动切换为每 5 分钟局部刷新。
  - **横屏时钟锁屏与累计总阅读时长**：设置 → 书架与锁屏新增 **时钟锁屏**（可选，默认关闭），横屏显示超大时间、中文星期、右上角实时电量与左上角历史全部总阅读时长；首页顶部亦放大字体同步展示今日与历史总阅读时长。
  - **睡眠与自动锁屏选项**：关机睡眠扩展为 4 档（`立即断电 / 浅睡 10 分钟 / 浅睡 30 分钟 / 永不关机`），自动锁屏支持 `1 分钟 / 10 分钟 / 30 分钟 / 关闭`。
- **按键自定义、设置重构与阅读优化**：
  - **电源键 / AI 键自定义**：支持在设置中通过弹窗列表选择短按/长按功能（含短按翻页），并修复锁屏唤醒按键偶尔需按两次的问题。
  - **6 大分类二级设置菜单**：主设置页整理为「常用设置」与「系统与维护」两大分组共 6 个二级分类，移除联网 OTA 功能，专注本地与 TF 卡稳定升级。
  - **FT6336U 触控灵敏度提升**：新增极轻快点 `Lift Up` 抬手捕获、空闲轮询兜底、共享 I2C 短暂超时防吞触、文字页阅读区全边距点击覆盖，以及轻微滑动容错翻页。
  - **纯文字书架设为默认**：去掉亚克力书架，默认采用纯文字书架卡片展示（大号书名、格式标签与进度条），跳过慢速封面擦屏以实现秒开。

### TF 卡卡刷升级步骤（推荐）

> **前提条件**：设备当前已经刷好兼容的 **kiikoread Metalio S31 底包**。如果你目前还是 Metalio 官方原厂固件，请先通过 [云造固件仓库](https://burner.cloudzao.com/zh/registry) 或四件套完整线刷一次进入 Anki&Read 系统，**切勿直接把单个应用 `.bin` 写入 `0x0`**。

1. **下载升级包**：从本仓库 [Releases](https://github.com/g4h/Metalio-S31-kiikoread/releases) 下载 `Metalio-S31-update.bin`（若下载的是 `kiikoread-metalio47-1.0.2.bin`，请将其重命名为 `Metalio-S31-update.bin`；若从官方原厂固件首次刷入，请使用 Release 中的 `anki-read-metalio47-1.0.2-merged-0x0.bin` 按 `0x0` 刷入）。
2. **拷贝到 TF 卡根目录**：将 `Metalio-S31-update.bin` 直接放在 TF 卡根目录（路径为 `/sdcard/Metalio-S31-update.bin`，不要放进子文件夹）。
3. **插入设备**：确保电量充足（建议 > 30%），将 TF 卡插回设备。
4. **进入系统升级**：在设备桌面打开 **设置 → 系统升级 → TF 卡升级**（如未立即识别到版本，点击 **重新检查 TF 卡**）。
5. **确认写入**：看到识别出的目标版本号（如 `1.0.2`）后，点击 **安装 TF 卡升级包**，再点击 **确认 TF 卡升级**。
6. **等待自动重启**：刷写约需数十秒，期间**请勿断电或拔卡**，写入校验完成后会自动重启进入新系统。卡刷不会清除书籍、字体、背单词进度（`.kprog`）和现有设置。

### 如何自己制作 Anki 词库（.kanki）与存放位置

> **开箱即用示例词库**：可直接从本仓库 [Releases (v1.0.2)](https://github.com/g4h/Metalio-S31-kiikoread/releases/tag/v1.0.2) 下载示例词库 [`coca20000.kanki`](https://github.com/g4h/Metalio-S31-kiikoread/releases/download/v1.0.2/coca20000.kanki)（含离线语音，约 197 MB），拷贝到 TF 卡 `anki` 目录（即 `/sdcard/anki/coca20000.kanki`）即可直接在「首页 → 背单词」中使用。

1. **准备 `.apkg` 词库**：在电脑端 Anki（Anki Desktop）中选择需要导出的牌组，点击 **文件 → 导出**，导出格式选择 **Anki 牌组包（`.apkg`）**；如果需要离线单词发音，请勾选 **包含媒体（Include media）**。
2. **安装电脑端转换依赖**（Python 3.10+）：
   ```bash
   pip install av numpy
   ```
3. **运行转换脚本生成 `.kanki`**：
   ```bash
   python tools/apkg_to_kiiko.py 你的词库.apkg 输出词库.kanki

   # 可选参数：
   # --name "自定义显示名"   指定设备上显示的牌组名（UTF-8 最多 31 字节，默认取牌组名或文件名）
   # --limit 100            仅转换前 N 条卡片（适合先小规模测试）
   python tools/apkg_to_kiiko.py 你的词库.apkg coca20000.kanki --name "COCA 20000"
   ```
   脚本会自动清理卡片 HTML 标签、提取单词/音标/释义/例句，并将内嵌 MP3/OGG/WAV 音频转码为 16 kHz 单声道 IMA-ADPCM 打包进单个 `.kanki` 文件。
4. **词库放到 TF 卡的哪里**：
   - **推荐路径**：在 TF 卡根目录新建 `anki` 文件夹，将生成的 `.kanki` 文件放入 **`TF卡:\anki\`**（设备内路径 `/sdcard/anki/xxx.kanki`，例如 `E:\anki\coca20000.kanki`）。
   - **其他自动扫描路径**：也支持 `/Anki/` 目录或直接放在 TF 卡根目录 `/`；若新拷贝了词库，在背单词词库页点右上角 **刷新** 即可重新扫描。
   - **伴生数据文件说明**：学习后会在 `.kanki` 同目录自动生成 `<词库名>.kanki.kprog`（学习进度）与 `<词库名>.kanki.kcfg`（牌组设置），以及 `/sdcard/anki/.last_deck`（上次词库记忆）。更换 TF 卡或备份进度时请一并保留 `.kprog` 和 `.kcfg`。
5. **在设备上打开学习**：点击 **首页 → 背单词** 选择词库即可开始，也可以在 **文件管理** 中直接点击任意 `.kanki` 文件打开。
6. **版权提示**：请仅转换个人学习用词库，切勿将受版权保护的 `.apkg` / `.kanki` 词库上传至公开仓库。

### 致谢

衷心感谢以下开源作者与项目提供的坚实基础：
- 感谢 **kiikoread 原作者 [wegooo-cell](https://github.com/wegooo-cell)** 开源的 [Metalio-S31-kiikoread](https://github.com/wegooo-cell/Metalio-S31-kiikoread) 与 [read-pico-reader](https://github.com/wegooo-cell/read-pico-reader) 优秀阅读固件框架与墨水屏波形优化。
- 感谢 **[CloudZao/Metalio-E-INK4-Plus](https://github.com/CloudZao/Metalio-E-INK4-Plus)** 提供的 Metalio S31 官方硬件与音频/睡眠底层参考实现。
- 感谢 **FSRS（open-spaced-repetition）** 开源记忆调度算法研究与社区支持。

## 当前正式版：rc104

- [官网在线刷机与版本选择](https://burner.cloudzao.com/zh/registry)
- [rc104 固件、TF/USB 包和 SHA-256](https://github.com/wegooo-cell/read-pico-reader/releases/tag/metalio-s31-v0.3.3-rc104)
- [版本日志](docs/CHANGELOG.md) · [板型与构建说明](docs/BOARDS.md)

正式二进制继续在统一发布仓库归档，本仓库维护 Metalio S31 源码；本仓库历史 Release 中带 test 的版本为早期预览版。Metalio 与 Pico 的芯片、供电、波形和分区分别适配，固件不能跨机型刷写。

### TXT自动目录

TXT会识别中文章节编号、Chapter、序言/番外等标题；有统一长分隔线的文本优先使用该结构，纯数字目录则结合连续编号保守判断。兼容标题前空格和长章名，不把短横线场景分隔或普通括号对白直接当成章节。

目录只保存紧凑的原文件定位，按需分配1KiB页，最多16384项、128KiB；标题最多缓存8条，正文沿用原有按段读取，不载入整本书。资源不足或候选过多时回退原分段目录，保留原有文件与分段限制。首次需流式扫描原文件，之后校验并复用索引缓存；缓存写入失败仍可阅读。

新增目录定位到旧阅读分段内部，不重排已有进度与书签编号，也不改写TXT。规则两机共用，编码支持仍按各板原实现；Pico/S31均支持UTF‑8、GBK，S31继续支持UTF‑16。

### 英文断行

TXT/EPUB横排优先保留完整英文单词，兼容撇号、重音字母和已有连字符。正文完整行的小空隙通过词间空格适度对齐，不拉散单词内部字距，段末行保持自然宽度。整词换行会留下至少行宽20%且三个字高的空白时，六字母以上的纯拉丁词可补显示用连字符；断点前至少三字母、后至少两字母，并至少消除一半留白。超长词和极窄行仍保留安全拆分；这是按宽度处理，并非词典音节断字。Pico/S31两机同步，不改原文、进度或书签的原文字节位置，重新排版后页数可能变化。竖排规则不变。

## 功能

- 设置 → 书架样式新增「液态玻璃书架」：每页九本，不透明封面、薄玻璃挡条和细层板；保留原样式及各机型原刷新策略，不增加补刷，选择随重启和配置备份保存。
- 首页、书架、文件管理与系统设置；支持 EPUB、TXT 和书内图片。
- 导入 TTF/OTF 系统及阅读字体，列表最多128款，支持字号、字重和抗锯齿设置。
- S31 冷暖前光、低亮度调节、按键振动、AI 键快捷菜单及 BLE 翻页器。
- Wi-Fi、热点和 USB 传书，官网 USB 刷机与联网 OTA；OTA 优先 GitHub Pages，官网备用。
- 阅读票根、壁纸、书架拼贴和透明书封锁屏，支持密码验证与阅读上下文恢复。
- rc103 的“关机睡眠”仅提供默认“浅睡10分钟后进入深睡”和“彻底断电”，移除单独锁屏省电设置。具体续航与深睡唤醒效果仍需实机验证。

## 安装与升级

使用电脑 Chrome 或 Edge 打开[云造固件仓库](https://burner.cloudzao.com/zh/registry)，选择 **Metalio E-Ink4 Plus**。

**首次安装必须先恢复 Metalio 官方固件，并从官方固件进入 BOOT。** 已有兼容 kiikoread 基础包可直接更新。网页默认保留机内设置，可选择是否清除数据；TF 卡文件保留，不做刷前备份。

TF 升级使用 Release 中的 `Metalio-S31-update.bin`，在设备“系统升级”中选择 TF 卡升级。应用 Bin 只用于兼容的 S31 双槽基础包，不能直接写到 `0x0`；完整初装请用官网或对应 USB 包。

## 构建

共享 `main/` 阅读器和 UI，S31 驱动及分区由 `boards/metalio47/` 选择。使用匹配 ESP32-S31 的 SDK、工具链及锁定组件，完整参数见 [docs/BOARDS.md](docs/BOARDS.md)。当前 rc104 的配置示例：

```sh
python3 tools/build_firmware.py --board metalio47 \
  --idf-metalio47 /path/to/metalio-esp-idf \
  --python /path/to/python --tools /path/to/espressif-tools \
  --managed-metalio47 /path/to/locked-managed-components \
  --output build/metalio47 \
  --s31-pie --s31-text-ripple --s31-reader-panel37 --s31-fast-reader-panels --s31-shelf37
```

保留原厂 GC48 / GL48 / DU20 数据和本板供电顺序；构建后核对芯片、项目、版本、分区及校验值。各模式的实验短波形、失败回退和验证限制见板型文档。

## 许可与贡献

许可按 [LICENSE](LICENSE)、[第三方声明](THIRD_PARTY_NOTICES.md)及各文件标识分别适用，与 Pico 的现有许可范围一致：已授予的 Apache-2.0 等权利保留；明确标注个人学习许可的新增原创内容按该许可适用，商用需相应权利人许可。

问题反馈与贡献请使用本仓库的 Issues 和 Pull Requests，并注明 S31 固件版本、板型与复现步骤。参考硬件及原厂实现：[CloudZao/Metalio-E-INK4-Plus](https://github.com/CloudZao/Metalio-E-INK4-Plus)。
