# OnlyMe 本机测试签名

普通用户版只分发用户态应用、运行库、声纹模型和许可文件。虚拟麦使用单独安装的 VB-CABLE 或 VAC Line 1。无需为应用申请内核驱动签名，普通 EXE 仍可能触发 SmartScreen 提示。开发用自签文件不能作为受信任的公开发行包。

## 签名应用副本

在 Windows 上安装 Windows SDK 的 x64 SignTool，编译后从项目根目录执行。以下示例只对当前 PowerShell 子进程使用 RemoteSigned，不会修改持久执行策略。

```powershell
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\tools\sign-local.ps1 -Target App -CreateCertificate
```

首次运行找不到可用证书时，脚本在 `Cert:\CurrentUser\My` 生成一个有效期一年的 RSA 3072 位代码签名证书，主题为 `CN=OnlyMe Local Test Signing`。私钥不可导出。再次运行时省略 `-CreateCertificate` 即可复用。签名使用 SHA-256，命令里的 `/sha1` 用于按证书指纹选择证书。

每次输出到新的 `test-signed\App-日期-时间\`，包含两个已签名的应用副本、未修改的运行库和 SHA256SUMS.txt。常用 build 目录中的文件不受影响。脚本检查签名者指纹并使用 SignedCms 检查签名消息，不会安装受信任根、修改启动选项或上传文件。自签证书没有公共信任链，Windows 可能报告 UnknownError 或 NotTrusted。没有使用在线时间戳服务。

## OnlyMeMic 独立驱动实验

详见 [驱动工程](driver/README.md)。驱动与普通版分别构建。以下命令先编译并检查驱动，再依次签署 SYS、生成并签署 CAT、签署安装工具、校验目录成员。不会安装驱动或证书到信任根。

```powershell
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\driver\fetch-wdk.ps1
.\driver\build-driver.cmd
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\driver\package-test.ps1 -CreateCertificate
```

本机测试签名不构成微软签发的正式驱动。正式分发前请核对 [Windows 内核驱动签名策略](https://learn.microsoft.com/windows-hardware/drivers/install/kernel-mode-code-signing-policy--windows-vista-and-later-) 和 [Microsoft 硬件开发者签名要求](https://learn.microsoft.com/windows-hardware/drivers/dashboard/code-signing-reqs)。

## 发布源码前

不要上传私钥、声纹、个人音频、设备日志、测试签名副本或模型缓存。项目提供的 .gitignore 只影响未跟踪文件，提交前请逐项检查暂存区。VoxDesk 48 kHz 权重仅限非商用，其他模型与运行库也要按各自许可处理。
