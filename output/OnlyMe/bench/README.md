# 研究工具说明

这里是**离线可复现的 Python 实验**。它不会打开麦克风、创建 Windows 端点或安装驱动。直接试听请打开本地生成的 `../demo/Listen.html` 或同目录 WAV。已跑出的数据保存在本地 `../evidence/`。这两个目录是本地测试产物，不纳入版本库。先看 `../OnlyMe.md` 第 5–7 节，区分模型吞吐量、音频对齐、本人首字和 Windows 读端延迟。

## 1　环境和下载边界

以下是 Windows PowerShell 命令。在本目录执行，建议使用 64 位 CPython 3.12。无需激活脚本。已验证环境为 Intel Mac 上的 CPython 3.12.14，Windows 命令和声卡待实机确认。macOS 可把 `py -3.12` 换成 `python3.12`，把 `.\.venv\Scripts\python.exe` 换成 `.venv/bin/python`。

```powershell
py -3.12 -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r requirements.txt
.\.venv\Scripts\python.exe checks.py
.\.venv\Scripts\python.exe latency.py --self-test
.\.venv\Scripts\python.exe checks.py ..\evidence\sc10-cases.csv ..\evidence\agent10-cases.csv ..\evidence\voxlock-cases.csv
```

最后一行只校验随包附带的 CSV、样本计数和双向输入哈希，不需要模型。`latency.py --self-test` 用合成信号自测算法。它不会输出真实声卡延迟。

实际复现要先联网安装依赖，并**明确选择**要下载的上游模型和样本。先阅读许可和 `prepare.py`。网络请求仅用于取固定版本的公共资源，脚本不会发送音频。下载本身不构成再分发许可。Scicom 标为 `other`，其说明明确权重许可尚未确定。没有确认使用条件时跳过该模型，可以只听已生成的对照，或选择具备相应授权的模型替换。

```powershell
.\.venv\Scripts\python.exe prepare.py --fetch samples voxlock
.\.venv\Scripts\python.exe prepare.py --fetch sc10 agent10
.\.venv\Scripts\python.exe prepare.py samples voxlock sc10 agent10
.\.venv\Scripts\python.exe checks.py --samples
```

- `--fetch` 从 Hugging Face、PyPI 文件服务或 GitHub 下载所选对象。若同名缓存校验失败，仅在带 `--fetch` 时替换。默认路径是本目录下的 `cache`，可用 `--cache 路径` 指定。运行推理时也用同一路径。
- 校验 SHA-256 后，加载 Scicom 指定版本的上游 `onnx_stream.py` 或 VoxLock 官方纯 Python wheel 内的代码。这个包里没有复制上述第三方代码或权重。若希望先审阅，可以在 `prepare.py` 和已下载缓存中检查。纯 Python wheel 通过本地导入使用，只走固定模型目录，无需登录或自动找最新权重。校验不通过就终止。
- [AISHELL-3](https://www.openslr.org/93) 的版本、24 个文件的名字与 SHA-256、注册和测试划分在 `aishell.json`。下载清单所指的 [公开数据集](https://huggingface.co/datasets/AISHELL/AISHELL-3) 覆盖四个说话人。语料许可见 `LICENSE-AISHELL-3.txt`。
- 主要研究资源为 [Scicom CPU 模型](https://huggingface.co/Scicom-intl/voice-isolator-cpu) 和 [VoxLock 1.3.1](https://pypi.org/project/voxlock/1.3.1/)。更多说明见工程方案。下载后可断网复现，升级任何依赖都应重新计时。

## 2　复现 74 项测试

下面的输出路径必须为空或不存在，避免误覆盖。先运行短测试，再跑完整矩阵。可删掉不用的模型命令。为了比较速度，建议按顺序运行。

```powershell
.\.venv\Scripts\python.exe experiment.py --model voxlock --quick --out runs\quick
.\.venv\Scripts\python.exe experiment.py --model sc10 --out runs\sc10 --all-audio
.\.venv\Scripts\python.exe experiment.py --model agent10 --out runs\agent10 --all-audio
.\.venv\Scripts\python.exe experiment.py --model voxlock --out runs\voxlock --all-audio
.\.venv\Scripts\python.exe checks.py --samples runs\sc10\cases.csv runs\agent10\cases.csv runs\voxlock\cases.csv
```

- `--quick` 为 5 项冒烟测试，不能替代完整结果。每次完整运行的输入音频总长 592 秒。实际耗时由机器决定。`--all-audio` 写出所有浮点 WAV，便于查失败样例，每个配置约 46 MiB。省略时仅保留 AB、AC 两个等响案例的混音和提取音轨，以及完整打分。
- Scicom 两款默认 10 ms，VoxLock 默认 40 ms。后者也可试 `--chunk-ms 8`、`16`、`24`、`32`。Scicom 只收 10 的整数倍至 80。注意相同模型换块长后性能和数值都可能变化。不要只输出 RTF。需要看 `push_p99_ms`、`calls_over_block`、说话人选错与音量损失。
- `cases.csv` 包含相同混音标识、参考人、输入哈希、计分秒数、原/输出 SI-SDR、改善、另一人的 SI-SDR、目标优势以及本人电平变化/非本人衰减。`target_margin_db>0` 仅表示目标比干扰更接近输出，不能当作“无残留”。只有 `pair` 行有此比较。`silent` 表示计分部分近静音。静音目标不计有效 SI-SDR，按失败另记。衰减计算的数值地板为振幅 1e-12。全静音时的极大数只代表数字静音。
- `AB_+6` 表示 A 在双方都活跃处比 B 强 6 dB，`AB_-6` 表示 A 更轻。`sir_db` 列永远从当前参考人的角度给出。`neither` 是混音中有两个人，注册者不在其中。`absent` 是另一人单独说话。`noise` 是固定种子的低频、合成有色噪声和脉冲。`triple` 只在三人同时活跃部分评分。
- 计时使用 `perf_counter_ns` 包住每次 `push`。按音频顺序喂入，不做实时睡眠。只在启动后做 1 秒预热，每项清空流并显式注册。`cpu_loop_rtf` 是进程 CPU 秒和音频秒之比，`wall_push_rtf` 为推进调用墙钟秒和音频秒之比。`first_nonempty_return_after_input_ms` 统计首个非空数组需要喂入多少音频，不检查样本是否为前导填充。全都不能代替实机测量。

## 3　用自有录音做离线试听

先在本地准备两个**不同**的单声道 WAV。`me.wav` 为仅本人的 6–10 秒干净录音，`room.wav` 为混合录音。对其他人的录音请先取得同意。录音用完即可删除。本人原始文件和生成物不要发给其他 AI。

```powershell
.\.venv\Scripts\python.exe experiment.py --model voxlock --enroll me.wav --input room.wav --out runs\own
```

只需要相应模型缓存，不依赖公开样本。输出 `processed.wav` 和 `summary.json`，16 kHz 单声道浮点。程序从本人片段选能量较强的连续 3 秒，不能自动判断里面是否混入了别人。输入和注册不会被上传。工具为短录音实现，长文件会占用更多内存。没有干净分轨时只给音频和运算统计。

## 4　附加的声纹与首字试验

```powershell
.\.venv\Scripts\python.exe -m pip install -r probe-requirements.txt
.\.venv\Scripts\python.exe prepare.py --fetch camp
.\.venv\Scripts\python.exe probe.py --out runs\probe
.\.venv\Scripts\python.exe guard.py --sc10 runs\sc10 --out runs\guard
```

`probe.py` 需要 `samples`、`sc10`、`camp`。`guard.py` 还要第 2 节带 `--all-audio` 的完整 Scicom 10M 10 ms 结果。使用 [3D-Speaker](https://github.com/modelscope/3D-Speaker) 的 CAM++ 中文版 [sherpa-onnx 导出](https://github.com/k2-fsa/sherpa-onnx/releases/tag/speaker-recongition-models)。Kaldi 80 维 Fbank，去时间均值、无 dither，16 kHz float32。只用独立的余弦核验，绝不把这个向量塞进另一个模型当条件。

`guard.py` 仅做事后因果模拟。取未加门限的 TSE 输出最近 640 ms，每 160 ms 评分一次，假定异步工作 40 ms 后生效。若窗口 RMS <0.0032 则维持状态。否则余弦阈值 0.30，切换用 5 ms 线性包络。每条 8 秒样本重置，首个判定最早 680 ms，从不回改过去样本。比较原状、初始放行和初始关闭。阈值用于展示代价，未调成可用产品。首次发声以输入中高于最大帧 RMS 的 5% 的首个 20 ms 帧为起点，后 300 ms 内输出比输入低超过 10 dB 标为明显丢失。在真实产品中还要测核验任务超时与状态切换，不能把离线模拟当作在游戏里跑过。

## 5　给 Windows 开发者的延迟协议

两端在同一台电脑上**同步录制**，原麦和虚拟读端必须独立。声源为模型能保留的本人语音。每端保存一份实际收到的单声道 WAV 与对应逐包 CSV。两个 WAV 可以不同时启动，但要覆盖相同内容。优先同时开始并多留首尾静音。只支持两端采样率一致的 16 kHz 或 48 kHz。禁用剪裁、归一化和自动移除静音。不同采样率应在测试端改为相同格式或同时重建包映射，不允许只改 WAV。

```csv
first_frame,frame_count,sample_qpc_100ns,ready_qpc_100ns,flags
```

- 全为十进制整数。`first_frame` 是该 WAV 内从 0 开始的帧号，`frame_count` 是包帧数，必须无缝覆盖。另存绝对设备位置有助诊断，但不得混用绝对索引与文件索引。
- `sample_qpc_100ns` 是 [GetBuffer](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudiocaptureclient-getbuffer) 的 `pu64QPCPosition`，已经是 100 ns 单位。`ready_qpc_100ns` 是 GetBuffer 成功后立即读的 QPC，按相同频率换算。使用宽整数或商余拆分避免乘法溢出，不能只拿系统启动以来的原始 QPC ticks。两个录音程序不能各自把开头清零。
- `flags` 按 WASAPI 原始位记录。1 为不连续，2 为有效静音，4 为时间戳错误。静音包写入对应长度的 0。预热后从有效连续段开始计分，不允许删除运行过程中的异常以获得通过。重连后另开一组文件。故障注入须单独记录。
- 用双路读者对实际收到的样本做比较。第一次做 B 空路由，只在受控本地环境测试，随后在同等条件下做完整 D。程序不负责生成这些实机录音。
 
```powershell
.\.venv\Scripts\python.exe latency.py --raw raw.wav raw.csv --virtual wet.wav wet.csv --out runs\latency
```

输出 `latency.json` 和 `matches.csv`，包括 `ready_ms` 与 `sample_ms`。主指标取同一内容所处两包的到达时差。默认搜寻 −40 至 +500 ms 的候选，归一化相关绝对峰值至少 0.35，排除主峰前后 2 ms 范围后，次峰不得达到主峰的 90%。120 ms 窗，每 200 ms 取一个，原始窗口标准差低于 −48 dBFS 不计。若有明显长延迟，用 `--search-ms 1500` 等扩大范围。不要用循环纯音、全静音、低信噪比混音或完全不同的内容测。

少于 200 有效匹配、覆盖率不足 95%、时间戳错误、断流、明显负延迟、接近搜索上限均为证据不足。`WITHIN_DELAY_BUDGET` 只表示该次读者增量通过延迟阈值，仍须检验吞字、失真、漏音、游戏帧时间与长稳。丢了的内容不能用同一句后半段对齐来证明首字完整。

## 6　连续开麦中的说话人切换

先按第 1 节准备公开样本和有条件评估的模型。下面两条命令默认分别跑三个配置。若只测一种，在末尾加 `--models voxlock` 或其他已准备好的名字。

```powershell
.\.venv\Scripts\python.exe continuity.py --case AB_+6 --out runs\continuity-AB.json
.\.venv\Scripts\python.exe continuity.py --case AC_+0 --out runs\continuity-AC.json
```

每个输入共 40 秒，固定注册 A，单次建流。将第 2 节的 8 秒混音减去干净的 A，得到旁人与合成环境声的底轨。五段依次为底轨、混音、底轨、混音、底轨。全程不清缓存，不重新注册。`AB_+6` 中 A 比 B 响 6 dB，`AC_+0` 中 A 与 C 等响。没有把 40 秒音频分成五次独立推理。这里的五段由相同素材重复拼接，包含原始句间停顿和补零，用于调查状态影响，没有模拟真实麦克风。

`attenuation_db` 衡量旁人活跃时的总能量衰减，数字近静音另标 `silent`。`delta_db` 是双方都在说话时 A 的 SI-SDR 改善，`target_margin_db` 是同一输出与 A、与旁人的 SI-SDR 之差。不要把三种值互相比较。这两组属于补充的针对性试验，不计入每个模型的 74 项或速度统计。
