# 实验记录怎么读

全部音频实验使用公开普通话素材。只有离线运算数据。没有用户的录音、Windows 采集结果、游戏帧率或联网通话数据。采集数据要在自己的电脑另存一份，复现时不要改写这里的结果。

| 文件 | 内容 |
|---|---|
| `sc10-cases.csv`、`agent10-cases.csv`、`voxlock-cases.csv` | 三个配置各 74 行。相同 `case` 的双人混音可以换 `ref` 看结果。`target_margin_db` 大于零才表示该方向更接近注册者 |
| 对应的 `*-summary.json` | 逐配置汇总、版本、CPU 时间、墙钟耗时和音质统计。离线吞吐量不能替代声卡和游戏实测 |
| `continuity-AB.json`、`continuity-AC.json` | 两个各 40 秒的连续输入。固定注册 A，反复加入、撤去 A，期间不清流状态。三段单独干扰与两段重叠分别报告 |
| `probe.json`、`windows.csv` | 声纹核验对历史时长的敏感程度。windows 指不同长度的音频时间窗。表内 A、B、C、D 为相对四份注册语音的余弦相似度 |
| `guard.json`、`guard-cases.csv`、`guard-scores.csv` | 34 个原始场景，各运行三种开关策略。含策略汇总、102 行逐项数据、延迟生效的模拟声纹评分。`available_ms` 已计入假定的 40 ms 运算时间 |

## 从三行数据理解验收

1. 打开 `voxlock-cases.csv` 找 `AB_+0` 的两行 `pair`。核对 `mixture_sha256` 一致，再看两次 `target_margin_db`，这对应 WAV 中的成功案例。
2. 找 `AC_+0` 的 `pair`，观察换成注册 A 时的负值。比较另一个人的 SI-SDR 与目标 SI-SDR。一个模型能改善平均音质，也可能选错人。
3. 找 `C,absent,A`，注册 A、只有 C 说话。`attenuation_db` 为负代表输出比输入更响。即使另外两行都很好，这一项仍须独立达标。

完整方法与局限见 `../OnlyMe.md` 第 5 节，命令见 `../bench/README.md`。注意静音输出在部分 CSV 中受计算下限影响可显示很大分贝数，以 `silent` 标记为准。
