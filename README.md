<p align="center">
  <img src="logo.svg" alt="OnlyMe 只传我" width="128">
</p>

# 只传我 OnlyMe · Windows 低延迟单人游戏虚拟麦克风

## 普通用户版 · 无需微软硬件开发者账号

完整解压 `OnlyMe-Windows-x64.zip`，双击 **OnlyMe.exe**，选物理麦克风并注册声纹。可以先做本地对比录音。要让游戏收到处理后的声音，需要电脑上已有一对虚拟音频端点。

| 已安装的驱动 | OnlyMe 虚拟麦写端 | 游戏或语音软件麦克风 |
|---|---|---|
| [VB-CABLE](https://vb-audio.com/Cable/) | CABLE Input | CABLE Output |
| [Virtual Audio Cable](https://vac.muzychenko.net/en/download.htm) | Line 1 (Virtual Audio Cable) | Line 1 (Virtual Audio Cable) |

优先使用 VB-CABLE。没有虚拟声卡时点「安装指引」，确认后打开官方网页。由用户自行核对许可、安装厂商驱动并按提示重启，再点「刷新」。系统播放设备保留为耳机。程序不静默安装驱动，不改系统信任或默认音频设备。设备名称变更或存在多对同名设备时，请先在 Windows 中核对设备。

便携版提供 VoxLock 1.3.1、CAM++、多声纹和游戏混合调度。声纹保存在 `%LOCALAPPDATA%\OnlyMe\profiles`，对比录音保存在 `%LOCALAPPDATA%\OnlyMe\recordings`。VoxDesk 原生 48 kHz 和其他仅限研究的模型不随便携版分发。未签名应用仍可能出现 SmartScreen 提示。请核对下载来源与 SHA-256。

### 创建 GitHub Release 附件

安装本项目的编译依赖，并用 Python 3.11 以上版本准备模型。打包器按白名单打包，通过哈希检查、解压回读和独立模型启动测试后写入 `dist/`。GitHub 发布时只选该目录中的 ZIP 和对应的 .sha256 文件。请勿直接压缩整个工作区。

```powershell
.\build.bat --test
python output/OnlyMe/bench/prepare.py --cache models_cache --fetch voxlock camp
python tools/package_portable.py --build build
```

便携包包含 Microsoft Visual C++ x64 运行库，发布者须具备对应再分发权。模型和依赖的许可说明见 `packaging/NOTICE.txt` 和包内 licenses 目录。以下章节也包含开发版专属选项。

## 本人多组声纹

在系统托盘右键退出旧版后打开 `build\onlyme-tray.exe`。已有 VoxDesk 48 kHz 或 VoxLock 1.3.1 主声纹可直接补录。两个模型的档案相互独立。

1. 第一次使用时，先在安静环境独自录制 20 秒主声纹。已有主声纹时不要重新注册，重建主声纹会替换该模型的全部补录。
2. 在 **本人补录** 选择轻声、升调、降调或激动报点，点 **补录 8 秒**，按所选状态自然说话。可只录需要的组，也可用旁边的 **导入 WAV**。导入时至少提供 3 秒单人录音，原生模式要求采样率不低于 48 kHz。
3. 选择 **日用** 或 **严格** 门控，再用对比录音检查轻声和旁人漏音。补录成功后会自动参加复核。**删除本组** 保留其他组。**删除全部声纹** 删除当前模型的主声纹和所有补录。

CAM++ 在注册时将每组与固定主声纹做相似度检查，避免通过逐次补录更换说话人。此检查有误判风险，请勿录入他人。每组保存一个 192 维特征向量，在同一份 DPAPI 加密档案内，不另存注册音频。实时复核复用当前音频的特征，所有补录合计最多增加 0.12 的匹配分数。它无法恢复分离模型已丢弃的音频。关闭门控时不使用补录。Agent 和 Scicom 未接入此功能。

```powershell
# 命令行修改的是磁盘档案。运行中的托盘实例需要重新启动隔离后才会读取
.\build\onlyme.exe variant --model vox48
.\build\onlyme.exe variant --model vox48 --slot soft --wav quiet48.wav
.\build\onlyme.exe variant --model vox48 --slot soft --remove
```

可选组名为 `soft`、`high`、`low`、`callout`。命令行导入会替换同名组。可通过 `--profile` 指定另一份现有的测试档案。

## 游戏混合调度

切换模型和调度前先停止隔离。游戏帧率优先时可选 **VoxLock 1.3.1 + 游戏混合**，勾选音质优先。此组合输出 48 kHz，分离模型内部为 16 kHz。要保留原生高频可选 **VoxDesk 原生 48 kHz + 游戏混合**，连续说话时性能核开销较高。程序不会自动替换模型或更改游戏的 CPU 设置。

- 在有性能核和能效核的 CPU 上，游戏混合让后台 CAM++ 优先在能效核运行。主分离仍为单线程，优先使用两颗性能核各一个逻辑处理器作为调度范围，不独占 CPU。
- VoxLock 的 40 ms 分块在虚拟麦缓冲充足时可以交给能效核，余量下降时回到性能核。渲染目标缓冲由 20 ms 增到 68 ms。某块在能效核上处理达到 55 ms 后，约 5 秒内暂停分配给能效核。面板的 E 核百分比表示分配给能效核的块数占比，不是 CPU 使用率。
- VoxDesk 的 8 ms 分块维持性能核处理，积压时可扩大性能核选择范围。以上两种模型在门控已完全关闭且信号持续很低约 400 ms 后，跳过安静帧的分离推理，仍保留输入窗口。新声音到来时恢复。持续噪声可能使省电逻辑无法触发。VoxDesk 与常规性能核模式相比，缓冲多 16 ms。
- 这里只调整 OnlyMe 工作线程。机器上游戏实际帧率、卡顿和通话效果仍需实测。可用以下命令在不打开麦克风的情况下比较合成停顿和持续输入。

```powershell
.\build\onlyme_tests.exe --probe-voice pcore vox48 2 pauses
.\build\onlyme_tests.exe --probe-voice game vox48 2 pauses
.\build\onlyme_tests.exe --probe-voice game quality 2
```

## 开发签名与发布

参见 [本机测试签名说明](SIGNING.md)。签名工具可生成开发用签名副本，不安装根证书，不更改驱动加载设置。普通版使用单独安装的现成驱动。[OnlyMeMic 实验驱动](driver/README.md) 单独构建，还没有通过内核加载和实机验证。推送前请核对 .gitignore 及实际提交文件，排除录音、声纹、模型、运行日志、证书和私钥。

## 原生 48 kHz 实验版

1. 如果旧版正在运行，等通话结束后右键托盘图标选择「退出 OnlyMe」。启动 `build\onlyme-tray.exe`，选择 **VoxDesk 原生 48 kHz**。安装了两个权重文件时默认选中此模型。
2. 物理麦克风的 Windows 共享格式请设为 48 kHz 或更高，虚拟线缆两端也推荐 48 kHz。语音聊天软件还可能再次压缩音频。
3. 点 **录制 20 秒主声纹**，在安静环境中独自说话。也可导入 48 kHz 或更高采样率的干净单人原麦 WAV。新版用连续 144,000 个采样点注册，独立保存 `voxdesk-48k-int8-v1.omprof`，保留原 VoxLock 档案。
4. 先点 **开始对比录音** 试听。检查自己轻声、变调和旁人单独说话，再测试同时讲话。满意后点 **启动虚拟麦隔离**。如果高负载下欠载和重同步持续增加，或本人被削弱，停止隔离后可切回 VoxLock 1.3.1。

原生模式在 48 kHz 上做注册和人声分离。每 8 ms 处理 384 个采样点，使用 1,536 点傅里叶变换和重叠相加。仅声纹复核的分析副本转为 16 kHz。输出没有拼接原麦高频，也不用旧模式的合成高频。常规渲染目标缓冲 56 ms，游戏混合模式 72 ms，另有分帧、推理和设备延迟。实验模型并不能保证阻止旁人的声音，尤其是多人同时说话。

**仅限非商用**。[VoxDesk 模型卡和训练来源](https://huggingface.co/babihoba/VoxDesk-VoxLock-48kHz/tree/16b227a69e148b156ce61eb801d4deaf3d50c740) 列出了 VCTK、EARS 和 ESC-50 的来源及限制。模型基于 [VoxLock v2](https://huggingface.co/arbazsiddiqui/voxlock)，接口参见 [VoxDesk 原生推理实现](https://github.com/8954sood/VoxDesk/blob/551d93e2f7bfa0bc30946391583ccc7c66c6d0b9/native/stream/src/native48.rs)。权重存放于本地缓存，程序启动时校验 SHA-256，不随代码分发。

```powershell
# 缺少权重时单独下载。去掉 --fetch 只做本地校验
.\.venv_bench\Scripts\python.exe tools/prepare_vox48.py --fetch
.\.venv_bench\Scripts\python.exe output/OnlyMe/bench/prepare.py --cache models_cache --fetch camp
# 本地 WAV 试听，不改变已注册声纹
.\build\onlyme.exe replay --model vox48 --quality --enroll-wav reference48.wav --input room48.wav --out isolated48.wav
# 测试公开普通话样本，以及模拟每 5 ms 采集一次的 40 秒调度测试
.\.venv_bench\Scripts\python.exe tools/check_native48.py build/onlyme.exe
.\build\onlyme_tests.exe --probe-voice pcore vox48 5
```

## 用 OnlyMe 同时录下原麦和处理后音频

1. 双击 `build\onlyme-tray.exe`，确认标题为「只传我 OnlyMe · 虚拟麦测试版」。关闭窗口只会隐藏到托盘。切回 VoxLock 1.3.1 时已有声纹仍可使用。
2. 选好物理麦克风和已注册的模型，点 **开始对比录音**。虚拟麦未启动时仅在本地录音，不需要启动线缆。若虚拟麦已经运行，通话会照常继续。原麦会收进周围人声，请在录音前征得在场者同意。
3. 看到计时后，正常说话、压低声音、停一下、边说边打字。点 **停止并保存两份录音**，然后戴耳机分别点 **试听原麦** 和 **试听处理后**。也可点 **打开录音目录**。
4. 每次录音保存在项目根目录 `runs_ab\日期_时间-毫秒\` 的独立文件夹。两份 WAV 按时间对齐，均为单声道 32 位浮点。录音不再限于 10 秒，最长受可用磁盘空间和单个 WAV 的 4 GiB 上限约束。隐藏窗口会继续录音，托盘右键也能停止。静音、停止隔离或退出会结束录音并保存已有的配对音频。

| 文件 | 保存的声音 |
|---|---|
| `01_原麦.wav` | 麦克风采集的单声道输入，保留设备采样率，在 OnlyMe 重采样、低切和降噪之前取出 |
| `02_处理后.wav` | 同一时间段的隔离结果，包含当前开启的降噪、门控、均衡与限幅，取自发送到虚拟线缆之前。VoxDesk 原生模式和 VoxLock 音质优先模式为 48 kHz，其余为 16 kHz |

## 声纹复核与试听

原有的 **VoxLock 1.3.1 + CAM++** 仍支持日用、音质优先、键盘抑制和人声明亮度增强。

### 录制 20 秒主声纹

点 **录制 20 秒主声纹**，在安静环境里独自说话，按提示先正常说 8 秒，再轻声、稍微提高音调、稍微降低音调各 4 秒。保持常用麦距，不要让旁人的声音进入注册录音。也可以导入一段干净的单人 WAV。

- VoxLock 1.3.1 分离模型固定接收 48,000 个采样点，即连续 3 秒。CAM++ 可以另外利用最多 18 秒经过筛选的录音，两个时长有重叠。
- 复核先按能量筛选片段，再分段检查音量、削波和与主声纹的一致性。保存的是合并后的声纹向量和采用的时长，随档案一起加密。时长是所用片段的长度，不能保证每一帧都是本人语音。
- 旧档案继续使用 3 秒参考。要启用长参考需要重新注册，成功后会替换当前模型的档案。筛选后不足以扩展时沿用 3 秒方案。以注册完成提示和面板显示为准。复核需要启用门控，无法还原分离模型已经去掉的语音。

音质优先模式给复核多留 40 ms，并用原注册频谱生成近似上下两个半音的辅助参考，只在本次运行中使用，不更改声纹档案。人声明亮度增强会轻微削减低中频，增强高频，并从分离后的 16 kHz 音频合成一小部分高频细节。输出为 48 kHz，无法恢复原麦的全部频谱。配合插值滤波器，约增加 41 ms 延迟。要切回低延迟，请停止录音和隔离后取消勾选「音质优先」再启动。若旁人声音容易混入，可保留音质优先并将门控改为严格。

- 轻声、尾音还有断续时，切换到 **日用**。日用和严格都会先让分离模型工作，再根据连续的声纹比较结果衰减旁人，可能漏出开头。**极限** 在 VoxLock 下要等匹配才开麦，可能切掉首字、轻声和短报点。关闭门控会绕过复核。多人同时说话时仍可能选错人。
- 中文 [CAM++](https://github.com/k2-fsa/sherpa-onnx/releases/tag/speaker-recongition-models) 使用旧档案内的归一化频谱近似计算参考特征。实时复核线程只看 VoxLock 分离结果，首次收集至少 240 ms，每隔约 160 ms 检查最近至多 640 ms。没有排队等识别结果。不会写入声纹，也不会把原始麦克风信号混入输出。命令行 `run` 或 `replay` 需指定 `--model voxlock --gate strict --verify-speaker`。离线回放在下一块使用复核结果，实时过期结果会被丢弃。
- 比较相同时间段的原麦和模型输出，模型保留下来的轻声也能开门。模型严重削弱的内容无法靠门控恢复。键盘抑制只从原麦判断敲击时间，传输的声音全部来自隔离模型。
- VoxLock 以 40 ms 分块，启动时按首块实际返回的样本数补齐，常规模式另留 20 ms 缓冲。实际端到端延迟还受推理、设备、线缆和语音应用影响。混合架构 CPU 默认选择游戏混合，面板可切回系统默认，重启隔离后生效。
- 双击 `runs_voice\listen.html` 试听公开测试样本，自己的录音可在软件里直接试听。
- OnlyMe 只处理送出的麦克风声音。若耳机里队友声音太小，请检查语音软件中队友音量、输出设备和 Windows 音量合成器。不要把耳机输出切到 CABLE Input。

离线复测使用项目已缓存的 AISHELL-3 样本和合成敲击声，不读取个人声纹。下面的命令会刷新试听页的新版音频。

```powershell
# 换机器后若缺少 CAM++，先单独下载并校验公开权重
.\.venv_bench\Scripts\python.exe output/OnlyMe/bench/prepare.py --cache models_cache --fetch camp
.\.venv_bench\Scripts\python.exe tools/check_voice.py build/onlyme.exe verified --fx --verify
.\.venv_bench\Scripts\python.exe tools/check_interruptions.py build/onlyme.exe
# 生成 60 秒连续试听，输入来自前两个命令生成的公开样本
.\.venv_bench\Scripts\python.exe tools/make_listening_sample.py
# 每 5 ms 送入一段样本，检查实时处理线程的欠载情况，不打开麦克风
.\build\onlyme_tests.exe --probe-voice pcore
.\build\onlyme_tests.exe --probe-voice pcore quality
# 对比普通和音质优先模式，重采样模拟的升降调同时会改变语速与共振峰
.\.venv_bench\Scripts\python.exe tools/check_pitch.py build/onlyme.exe
# 用当前用户已有的注册档案离线处理
.\build\onlyme.exe replay --model voxlock --quality --gate daily --input input.wav --out quality.wav
```

面向 Windows 10/11 x64（已在本机 **Intel Core i5-14600KF + Maono DGM20 USB 麦 + VB-CABLE** 上完成编译、单元测试与实机路由验证）。

- **全本地 CPU 推理**，每个模型单线程，声纹复核单独运行。不占用游戏显卡，不上传音频，不接管系统耳机播放。
- **真正固定本人声纹注册（Target Speaker Extraction, TSE）**：使用 Windows 用户级 **DPAPI (`CryptProtectData`)** 加密存储并绑定模型 SHA-256；禁止自动追踪最响者、禁止原声回退。
- **强制静音保护（Fail-Closed）**：未注册、手动静音、模型异常、非有限值、设备拔插或队列溢出时，立即递增代际号、清空旧缓存并输出数字零。

---

## 目录结构

| 路径 | 说明 |
|---|---|
| `engine/` | C++20 无锁音频核心：SPSC 环形队列、有状态 Kaiser-Sinc 重采样与时钟漂移补偿（ppm）、温和 HPF、无前视峰值保护、本人发声双阈值滞回门控、DPAPI 档案存储、管线调度与故障隔离 |
| `windows/` | WASAPI 事件驱动共享模式采集/渲染（`IAudioClient3` 低延迟周期协商 + MMCSS `Pro Audio`）、CPU Sets 大小核拓扑查询、P1/P2 双路独立 QPC 100 ns 诊断采集器 |
| `models/` | 固定 SHA-256 校验、CPU 单线程 `ORT_SEQUENTIAL`（关闭 spinning）会话、C++ 流式 **VoxLock 1.3.1 INT8**（Apache-2.0）与 **Scicom 10M / Agent 10M INT8**（仅本地研究评估）适配器 |
| `tools/onlyme_cli/` | 命令行工具 `onlyme.exe`（`devices` / `diagnose` / `enroll` / `delete-profile` / `replay` / `run`） |
| `app/onlyme_tray/` | 轻量原生 Win32 托盘控制面板 `onlyme-tray.exe`（支持 `Ctrl+Alt+M` 全局静音、同步对比录音和本地试听） |
| `tests/` | C++20 单元测试与故障注入测试 `onlyme_tests.exe` |
| `output/OnlyMe/` | 研究文档（`OnlyMe.md`、`ROOM_TEST.md`、`START_HERE.md`）与离线基准脚本 `bench/`；`demo/` 试听页和 `evidence/` 实验记录为本地生成产物，不纳入版本库 |

---

## 快速上手（打游戏直接使用）

### 第 1 步　确认虚拟声卡

已有 VB-CABLE 时直接使用，无需改驱动参数。当前设备和空路由延迟取决于机器负载、驱动、采样率与缓冲。关闭语音软件和游戏后可以用 `python driver/check-route.py --route vbcable --local-only` 测试。该测试会向虚拟麦发送合成测试音，请勿在通话中运行。

### 第 2 步：启动托盘版 `build\onlyme-tray.exe`
1. 双击运行 `build\onlyme-tray.exe`
2. 选择物理麦克风（如 `麦克风 (DGM20 USB Microphone)`）和虚拟线缆写端 `CABLE Input (VB-Audio Virtual Cable)`
3. 选择隔离模型：
   - **Agent 10M INT8**（10 ms 步长，原生本人发声概率门控，14600KF 单线程 P50 ~2.0 ms / P99 ~3.5–4.2 ms；注意：上游权重许可尚未明确，**仅限本地个人研究评估，不可随产品再分发**）
   - **VoxLock 1.3.1 INT8**（40 ms 步长，**Apache-2.0 开源许可**，14600KF 单线程 P50 ~14.0 ms / P99 ~24.9 ms）
4. 如果还没有对应声纹，点击 **「录制 20 秒主声纹」**，保持房间安静，按平时打游戏的麦距自然说话，也可导入干净的 WAV。声纹经 DPAPI 加密存到 `%LOCALAPPDATA%\OnlyMe\profiles\`。
5. 点击 **「启动虚拟麦隔离」**，然后在游戏 / Discord / KOOK / YY 中把麦克风输入选为 **`CABLE Output (VB-Audio Virtual Cable)`**。
6. 确认状态显示 **`🟢 隔离生效中`**，点击 **「隐藏到托盘」** 即可零界面开销运行。按 `Ctrl+Alt+M` 可随时毫秒级清空队列并静音。

---

## 命令行（CLI）与构建说明

### 重新编译与运行单元测试
```cmd
build.bat --test
```
要求已安装 Visual Studio 2022 Build Tools（MSVC x64 + CMake + Ninja）及位于 `third_party/onnxruntime-win-x64-1.19.2` 的官方 ONNX Runtime C++ CPU SDK。

### 常用 CLI 命令
```powershell
# 1. 列出真实 WASAPI 端点 ID、支持周期与 14600KF 大小核拓扑
.\build\onlyme.exe devices
.\build\onlyme.exe devices --json

# 2. 录制 8 秒声纹注册（DPAPI 加密）
.\build\onlyme.exe enroll --model agent10 --record-seconds 8 --mic-id "DGM20"

# 3. 命令行直接启动实时虚拟麦（Ctrl+C 安全停止）
.\build\onlyme.exe run --mic-id "DGM20" --cable-render-id "CABLE Input" --model agent10 --gate daily --affinity pcore

# 4. 离线文件处理与 C++ 单线程速度测量
.\build\onlyme.exe replay --model voxlock --enroll-wav me.wav --input room.wav --out isolated.wav

# 5. P1/P2 本地封闭延迟诊断（请先关闭占用 VB-CABLE 的游戏/语音软件）
.\build\onlyme.exe diagnose --raw-id "DGM20" --cable-render-id "CABLE Input" --cable-capture-id "CABLE Output" --local-only --mode B --period-ms 2.67 --seconds 60 --out runs_live_b
.\.venv_bench\Scripts\python.exe output\OnlyMe\bench\latency.py --raw runs_live_b\raw.wav runs_live_b\raw.csv --virtual runs_live_b\wet.wav runs_live_b\wet.csv --out runs_live_b\audit
```

---

## 许可证

本项目源代码采用 [MIT 许可证](LICENSE) 发布，Copyright (c) 2026 YRRLYB。

第三方组件、模型权重和测试数据不适用 MIT 许可证，其授权条款以各自项目为准，详见下文。

## 引入的开源项目

| 项目 | 用途 | 许可证 |
|---|---|---|
| [VoxLock 1.3.1](https://huggingface.co/arbazsiddiqui/voxlock/tree/2413b292bc2c337bfc19a9802aaf3e011e68e9c4) | 本人声纹分离模型（`enroll.onnx`、`chunk_int8.onnx`）。本仓库不保存权重，运行时校验本地缓存；便携版随包分发权重，声明见 `packaging/VoxLock-NOTICE.txt`。 | Apache-2.0 |
| [CAM++ / 3D-Speaker](https://www.modelscope.cn/models/iic/speech_campplus_sv_zh-cn_16k-common)（[sherpa-onnx ONNX 导出版](https://github.com/k2-fsa/sherpa-onnx/releases/tag/speaker-recongition-models)） | 声纹复核模型（`campplus.onnx`）。 | Apache-2.0 |
| [ONNX Runtime 1.19.2](https://github.com/microsoft/onnxruntime/releases/tag/v1.19.2) | CPU 推理运行时。本地构建使用官方 C++ SDK，便携版随包分发 `onnxruntime.dll`。 | MIT |
| [Cableloom](https://github.com/n3dypop/cableloom/tree/58f72a6abc0aec3672561c4c81c6618344f64643/driver) | OnlyMeMic 实验驱动的 WaveRT 端点支持、PortCls 注册与 INF 初始结构改编自该项目，详见 `driver/README.md`。 | MIT（见 `driver/LICENSE-Cableloom.txt`） |
| [AISHELL-3](https://www.openslr.org/93) | 离线基准测试与公开试听样本。 | Apache-2.0（见 `output/OnlyMe/bench/LICENSE-AISHELL-3.txt`） |

离线基准脚本使用的 Python 依赖（`numpy`、`onnxruntime`、`soundfile`、`soxr`、`kaldi-native-fbank`）列于 `output/OnlyMe/bench/requirements.txt` 和 `output/OnlyMe/bench/probe-requirements.txt`，遵循各自的上游许可证，未包含在便携版中。

## 其他组件与使用限制

- **VoxDesk 原生 48 kHz**：模型权重仅限非商用，不随本仓库或便携版分发，可通过 `tools/prepare_vox48.py --fetch` 单独下载，模型来源见 [VoxDesk 模型卡](https://huggingface.co/babihoba/VoxDesk-VoxLock-48kHz/tree/16b227a69e148b156ce61eb801d4deaf3d50c740)。
- **Scicom 10M / Agent 10M INT8**：上游仓库标注 `license: other`，权重许可证尚未明确，仅限本机研究评估，不可再分发。
- **VB-CABLE、Virtual Audio Cable**：独立的第三方产品，其安装程序、驱动及许可均不包含在本项目中。

## 隐私边界

声纹档案仅保存在本机当前 Windows 用户账户的 DPAPI 加密文件中，可随时通过程序删除或覆写；程序运行期间不发起网络请求。

---

<p align="center">
  <img src="signature.svg" alt="Yrrlyb Signature" width="200">
</p>
