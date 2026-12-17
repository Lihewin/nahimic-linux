# nahimic-linux

把 Windows 上的 Nahimic APO4 音频处理重建为 PipeWire 上的 LADSPA 插件，附一个终端控制面板。

A PipeWire LADSPA port of the Nahimic APO4 processing chain, with a terminal control panel.
No vendor code is included or redistributed; see the disclaimer at the end.

## 这是什么

Windows 的音频增强驱动是 audiodg 里加载的 APO（Audio Processing Object）COM 组件，Linux
上没有对应物。这个项目没有转译二进制，而是按逆向出来的处理图重建了同一条链：参数取自
驱动包里的 `.nsx` 调音数据，滤波器的数学形式与原版实现一致，整条链跑在 PipeWire 的
`filter-chain` 模块里。

```
应用 -> Nahimic Linux 虚拟 sink -> LADSPA 插件 -> 真实声卡
```

## 已完成

端点链，顺序与原版 `g_RenderGlobal_desc` 一致：

| 环节 | 说明 |
|---|---|
| 输入与输出增益 | 平滑斜坡，避免拉链噪声 |
| 参数均衡 | 十个可配置双二阶，八种类型：低通、高通、带通两种、陷波、全通、峰值、两种搁架 |
| 十段均衡 | 32 Hz 到 16 kHz，17 个原厂预设，可在面板里用推子手调 |
| 低音、高音、人声 | RBJ 搁架与峰值，基准值取自原厂模式 profile |
| 设备校正 FIR | 2048 抽头分段频域卷积，实测与原厂抽头的直接 DFT 差 0.00 到 0.02 dB |
| 多段压缩 | 2 到 5 段 LR4 分频，段内快压限，随模式开关 |
| 两段动态控制 | 250 Hz 分频，低段单检波器，高段短中长三检波器取最严 |
| 立体声展宽 | 中侧处理，只提升带限的差信号，单声道信号逐样本不变 |
| 音量提升 | 0 到 12 dB |
| 低音增强 | 频率与增益随音量滑动 |
| 十八段扬声器保护 | 频域逐段衰减，阈值逐段取自 profile |
| 限制器与钳位 | 64 采样前瞻峰值限制，天花板 -1 dBFS |
| 虚拟环绕 | 立体声上混 7.1 后按方位双耳卷积，方向取 5 度网格插值 |

麦克风链是独立插件，默认关闭，只创建一个可选输入源，不改系统默认输入：

| 环节 | 说明 |
|---|---|
| 降噪 | 统计式谱减加判决引导先验 SNR，增益下限 -30 dB，稳态噪声实测降 29.6 dB |
| 噪声门 | 向下扩展器，手动或自动阈值，3 dB 迟滞 |
| 十段采集 EQ | 31 Hz 到 16 kHz |
| 两段采集压缩 | 200 Hz 分频，阈值 -36 dB，参考 -12 dB |

其他已完成的部分：

1. 四个模式：Music、Movie、Gaming、Communication，参数取自原厂模式 profile。
2. 运行时设备识别：按 HDA 子系统号自动匹配编译进来的调音数据，可用环境变量覆盖。
3. 终端面板四页：渲染链、麦克风、均衡器推子、参数均衡。
4. 所有参数走共享内存块，插件只有四个音频端口、没有控制端口。
5. 测试：DSP 单元测试、链路频响回归、各功能电平验证、稳定性与 CPU 开销。

## 未完成

1. 采集侧回声消除与波束成形。原版有 `AECState` 与 `BeamFormingState`，需要双麦或阵列输入。
2. Clarity、VBBCompressor、ImpactNoiseReduction、ClickSuppressor 四个处理块。
3. SonicMapper2 的雷达与光标模式，本质上是图形界面功能。
4. 混响：冲激响应由原厂服务端下发，安装包里没有独立文件。
5. 动态 3D 旋转：原版配合应用做头部朝向，当前虚拟环绕是固定摆位。
6. 多声道直通：整条链只处理立体声，没有 5.1 或 7.1 输入与声道映射。
7. 按应用自动切换配置，即原版的 Smart 与 dynamic 配置档。
8. Dolby、ROG、ENC 这类第三方插件钩子。

## 已知限制

1. 十八段保护的段边界（40 Hz 到 16 kHz 对数分度）是估计值，二进制里只有逐段阈值。
2. DRC 的律制用 `1 - Rate` 做斜率，短中长时间常数未在 profile 里下发，用可配置缺省。
3. 上混矩阵是常规的中置、侧、后抽取，未还原原版 `UpMix8FromAny` 的系数。
4. 虚拟环绕开启时约一成的单核开销，默认关闭。
5. 整链固定延迟约 5 ms 的块长加卷积延迟。

## 安装

需要 gcc、make、python3，以及带 `libpipewire-module-filter-chain` 的 PipeWire。

```
make                 # 构建插件、面板与测试工具
./tests/run.sh       # 跑一遍验证
./install.sh         # 装到 ~/.local 并写入 PipeWire 配置
systemctl --user restart pipewire pipewire-pulse wireplumber
wpctl status         # 找到 "Nahimic Linux" 的编号
wpctl set-default <编号>
nahimic-tui
```

安装脚本在写配置前会先 dlopen 一次插件做自检，插件加载失败就中止，避免把音频服务拦在启动前。
卸载：`./install.sh --uninstall`，再重启音频栈。

## 控制面板

```
 Nahimic Linux   <机型>   CPU 1.6%   plugin: active   [render]
 Mode    1 Music   2 Movie   3 Gaming   4 Communication
  Bass boost            +0.0 dB
  Treble boost          +0.0 dB
  Voice boost           +0.0 dB
  Equalizer            Heavy Bass  [on]
  Volume stabilizer    on
  Speaker protection   on
  Limiter              on
  Multiband comp       on (2 bands)
  Virtual surround     off  speakers at +/-30 deg
  Stereo widening      off  width 0.50
  Volume boost         off  +6.0 dB
  Parametric EQ        off
  Input gain            +0.0 dB
  Output gain           +0.0 dB
  Mute                 not muted
 L [#########...........]  -31.1 dB   R [########............]  -34.6 dB
 gain reduction   -3.2 dB    protection  -1.4 dB    sink volume  80%
```

按键：`1` 到 `4` 切模式，上下选行，空格开关，左右调值，`p` 切 EQ 预设，`m` 静音，
`tab` 在渲染、麦克风、均衡器、参数均衡四页之间循环，`s` 保存，`q` 退出。

均衡器页是十段推子，上下每次 0.5 dB，范围正负 12 dB：

```
 Equalizer   on   Heavy Bass
  +6         #     #
  +3   #     |     |
  +0                     #     #     #     #     #           #
  0dB     32    64   125   250   500     1k     2k     4k     8k    16k
        +2.0  +7.0  +5.0  +0.0  -1.0  +0.0  +0.0  +0.0  +2.0  +1.0
```

参数均衡页是十条可配置滤波器，`t` 在类型、频率、增益、Q 与开关之间切换编辑对象。
麦克风页的 `i` 把系统输入临时切到本链，再按一次切回。

## 配置

`~/.config/nahimic-linux/config.ini`，键值对，面板里按 `s` 会写回：

```
mode = 0                 ; 0 Music 1 Movie 2 Gaming 3 Communication
comp = 1                 ; 多段压缩
comp_bands = 2           ; 2 到 5
protect = 1              ; 十八段保护
protect_max_db = 24      ; 单段最大衰减
spatial = 0              ; 虚拟环绕
spatial_angle = 30       ; 虚拟扬声器张角
eq_preset = 5            ; 原厂预设编号，-1 为自定义
eq_band0 = 6             ; 自定义十段增益，eq_preset = -1 时生效
peq = 1
peq1 = peak,3000,3,1.2   ; 类型,频率,增益dB,Q
mic_enabled = 0          ; 麦克风链总开关
mic_nr_over = 1.5        ; 降噪强度
```

环境变量：`NAHIMIC_DEVICE` 指定机型，`NAHIMIC_HRIR` 指定 HRTF 套，
`NAHIMIC_CTL_PATH` 与 `NAHIMIC_MIC_CTL_PATH` 挪开共享内存块，`NAHIMIC_NO_VOLUME`
与 `NAHIMIC_NO_INPUT_POLL` 关掉面板的轮询。

## 调音数据

`src/profiles.h` 由 `tools/gen_profiles.py` 从原厂 `.nsx` 生成，仓库里附的是一份示例数据。
换机器请用自己的驱动包重新生成，插件代码不需要改，同时会刷新测试用的
`tests/fir_expected.txt`：

```
make profiles \
  DEVICE=<解包目录>/Devices/<SUBSYS>_<SMBIOS>_<FormFactor>.nsx \
  PROFILES=<解包目录>/AudioProfiles \
  PRESETS=<应用包>/Settings/v1/EQPresets
```

`.nsx` 在厂商驱动包的 CAB 里，按本机 HDA 子系统号挑选：

```
grep -m3 Subsystem /proc/asound/card0/codec#0
```

HRTF 数据同理，`make hrir` 从应用包的 `Assets/HRTF/*.hex` 生成，生成的二进制不进仓库。
设备识别命中哪一套数据可以用 `./offline-test --device` 查。

## 测试

`make check` 运行全部测试。`make check-dsp-vectors` 使用合成信号和 FIR 系数，
逐字节对比默认构建、禁用 AVX-512 的构建和标量构建，无需设备配置或音频服务。
测试覆盖 FFT 正反变换、不同分区数、原地处理、静音、复位及冲激响应。
非默认舍入模式另用 `-frounding-math` 编译测试。

在 x86-64 上用 GCC 或 Clang 构建时，插件会在运行时检测 AVX。支持 AVX 的机器
可以加速 64 点及以上的 FFT，其他情况沿用标量实现。无需添加 `-march=native`。
支持 AVX-512F 时，部分分区卷积可在初始化时额外保存按 16 个频点分组的系数副本。
原始系数和完整输入历史始终保留。只有频谱、舍入模式和输出检查通过时才复用共轭
频点。额外内存分配失败时仍可使用原有卷积路径。

如需对照，可在原有 `CFLAGS` 中追加 `-DNH_NO_AVX512` 仅禁用该卷积优化，
或追加 `-DNH_NO_SIMD` 禁用所有显式 SIMD 内核。更改参数后请先运行 `make clean`。
逐位比较请使用默认浮点选项。显式启用 `-ffast-math` 或 `-ffp-contract=fast`
时保留标量实现。

`./tests/run.sh` 运行以下集成测试，退出码非零表示有失败：

1. DSP 单元测试：分频重建、压缩静态曲线、噪声门深度、降噪效果、逐段保护、DRC 律制、双耳定位。
2. 链路频响回归：与 profile 抽头的直接 DFT 对比，容差 0.35 dB。
3. 各功能电平验证：多段压缩、虚拟环绕、立体声展宽、音量提升、参数均衡、十段推子。
4. 稳定性与开销：满幅噪声 10 秒无 NaN、峰值不超 1.0、CPU 占实时比例。

没有生成 HRTF 数据时，相关用例会跳过而不是报错。

## 目录

```
src/nahimic_ladspa.c   渲染链：LADSPA 描述符、处理链、控制块
src/capture.c          麦克风链，独立的 LADSPA 插件
src/dsp.c/.h           biquad、FFT、分段卷积、分频、压缩、噪声门、降噪、保护、双耳卷积
src/ctl.h              共享控制块布局
src/device.c/.h        设备识别与调音数据注册表
src/ini.c/.h           配置文件
src/profiles.h         生成的调音数据
tui/nahimic-tui.c      终端控制面板
host/offline.c         不依赖 PipeWire 的驱动与测试工具
tools/gen_profiles.py  .nsx 到 C 头文件的生成器
tools/hrir_import.py   HRTF 数据格式转换
tools/check_fir.py     频响回归检查
tools/ctl-dump.c       打印共享控制块
data/50-nahimic.conf   渲染侧 filter-chain 片段
data/51-nahimic-mic.conf 麦克风侧片段
tests/run.sh           测试入口
```

## 声明

1. 本项目与 Nahimic、A-Volute、SteelSeries、Uniwill、机械革命（MECHREVO）及其关联公司
   没有任何关系，未获其授权、认可或支持。文中出现的产品名称与商标归各自所有者。
2. 项目中的调音数据与滤波器系数派生自随机器提供的驱动安装包，仅用于在同一台机器上恢复
   本机硬件应有的声音表现。使用者应自行确认所在地区的法律与许可条款。
3. 代码按现状提供，不承诺任何效果或安全性。扬声器保护是近似实现，不要以极限音量去验证；
   因使用本软件造成的设备损坏或听力损伤，作者不承担责任。
4. 项目中不含任何厂商源代码，全部实现来自对公开分发的二进制与调音文件的静态分析。

## 致谢

1. Hermes Agent（Nous Research）完成了逆向分析、实现、测试与文档。
2. DeepSeek 提供了驱动该 agent 的模型。
3. PipeWire、Ghidra，以及 RBJ Audio EQ Cookbook 的作者们。

## 许可

GPL-2.0-or-later，见 `LICENSE`。

## 可选扬声器空间矩阵

将宿主进程的 `NAHIMIC_SPEAKER_MATRIX` 设为本地校准文件路径。仅支持 48 kHz 双声道，
在插件实例化时读取一次。文件缺失、无效、设备 ID 不匹配或采样率不支持时沿用原有处理。
启用耳机双耳渲染时跳过扬声器矩阵。仓库不包含实测校准文件。

默认使用模式的扬声器环绕和上混开关，两者都开启才使用矩阵。若要通过面板的展宽开关
直接控制矩阵，在配置文件中设置 `speaker_follow_widen = 1`。矩阵开启时不叠加普通展宽。
混响由该模式的混响开关与增益控制，相对校准增益最多提升 12 dB。矩阵使用 1024 点正弦窗、
50% 重叠和 256 帧处理块，额外缓冲 768 帧（16 ms），另计校准滤波器自身延迟。
切换路径时延迟发生变化。设备校正 FIR 和保护仍在矩阵之后执行。

校准文件按以下顺序紧密排列，数值使用小端序。

1. 8 字节标志，ASCII `NHSPK01` 加一个零字节。
2. 32 字节设备 ID，零结尾并补零，须与实际加载的配置完全匹配。
3. 一个 float32，记录测量房间响应时的混响增益，范围为 −60 至 0 dB。
4. 六组响应，每组为一个 uint32 抽头数和相应数量的 float32 系数。每组允许 1 至 32768
   个抽头，单个系数绝对值不超过 2。依次作用于中心、两路加权中心、侧向、左房间、右房间。
   房间响应使用中心信号作为输入，已包含测量时的增益。校准文件末尾不能附加其他内容。

`make check-speaker` 使用合成校准验证设备匹配、错误输入、复位、矩阵延迟和混响比例。
