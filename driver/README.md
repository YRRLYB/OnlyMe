# OnlyMeMic · Windows x64 驱动实验

**状态**　完成本地构建、INF 校验、测试签名、文件目录匹配和用户态传输单元测试。没有在 Windows 内核中加载。尚未验证设备安装与卸载、实际音频、延迟或系统稳定性。不要把此测试包放进面向普通用户的发行版。

## 音频路径

OnlyMe 负责 WASAPI 采集、声纹分离和降噪，写入播放端 OnlyMe Input。PortCls/WaveRT 驱动通过同一个时钟把数据转交给录音端 OnlyMe Microphone。支持 Windows 10 2004 及以上 x64，驱动设备格式 48 kHz、双声道、32 位整数 PCM。共享模式下 Windows 音频引擎可以向应用提供 float 格式。

驱动固定队列为 96 帧，等于 2 ms。它不包括音频引擎、分离模型、设备队列、聊天软件或网络延迟。图形界面和命令行默认优先 VB-CABLE。开发版可显式选择 OnlyMe 端点。INF 将这对端点标为不自动选作系统默认设备。其他应用若主动向该播放端写入声音，同样会进入录音端，请勿将其设为系统扬声器。

## 构建及验证

依赖 Visual Studio 2022 Build Tools x64 C++、Windows SDK 10.0.26100.0 和 WDK x64 10.0.26100.6584。按 [测试签名说明](../SIGNING.md) 在项目根目录构建。WDK 从微软 NuGet 包提取到本地 third_party，使用固定 SHA-256。请先核对 [WDK 使用条款](https://www.nuget.org/packages/Microsoft.Windows.WDK.x64/10.0.26100.6584)。无需系统级安装 WDK。

- `build-driver.cmd` 编译并运行共享传输代码测试，构建 SYS 与安装工具，运行 InfVerif 的 /w、/u、/h 和 Inf2Cat 可签名性检查。
- `package-test.ps1` 在 `build_driver/test-时间戳/` 生成独立本机测试包。签名后不得单独替换其 SYS 或 INF。
- `OnlyMeMicSetup.exe check` 只读检查 INF 类别、目录成员哈希及 Windows 目录签名信任。0 表示这些检查通过，2 表示自签根不受信任，1 表示其他错误。通过这些检查也不保证内核接受驱动。
- `OnlyMeMicSetup.exe status` 查询精确的 ROOT\\OnlyMeMic 设备。0 表示单个实例已启动，3 表示没有已正常启动的唯一实例。
- 仅在具有适当 Windows 签名和管理员授权的隔离测试环境使用 `OnlyMeMicSetup.exe install` 和 `OnlyMeMicSetup.exe uninstall`。安装程序不会修改证书信任或启动策略。3010 表示 Windows 要求重启，不会自动重启。

## 真实设备验收

1. 在可还原的测试环境检查安装、重复安装、设备管理器状态及原系统默认设备是否保持不变。用 `onlyme devices --json` 确认一对 48 kHz 端点。使用前关闭在线语音、游戏和占用这对端点的音频应用。
2. 仅在该测试环境执行以下命令，第一条只枚举，第二条发送 45 秒合成测试音并评估回录。脚本找不到指定路由时退出，不回落到其他线缆。测试需要项目已有的 Python 音频依赖。

```powershell
.\.venv_bench\Scripts\python.exe driver/check-route.py --route onlyme
.\.venv_bench\Scripts\python.exe driver/check-route.py --route onlyme --local-only
```

3. 检查 `runs_route_onlyme_*/audit/latency.json`，确认有至少 200 个有效窗口、覆盖率不低于 95%、无时间戳或断流错误。当前项目空路由验收预算为 P50 ≤ 25 ms、P95 ≤ 35 ms、P99 ≤ 45 ms。
4. 依次验证静音、应用异常退出、停止后重开、多个读端、设备禁用恢复、睡眠唤醒、负载下的连续播放和卸载。测试驱动前保留系统快照。

## 来源

端点声明、PortCls 注册、WaveRT 流接口和 INF 初始结构改编自 [Cableloom](https://github.com/n3dypop/cableloom/tree/58f72a6abc0aec3672561c4c81c6618344f64643/driver)，保留 [MIT 许可](LICENSE-Cableloom.txt)。OnlyMe 采用单设备、固定格式，未引入其管理器、VST 或自定义控制接口。传输代码、时钟、安装程序和应用路由在本项目中实现。参考 [Microsoft 虚拟音频设备示例](https://learn.microsoft.com/windows-hardware/drivers/audio/sample-audio-drivers)。
