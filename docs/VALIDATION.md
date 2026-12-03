# 原生 Linux 解码验证记录

环境：

- 板卡：RK3506J，3×Cortex-A7，Linux 6.1，ALSA `plughw:0,0`
- 主机：WSL2 Ubuntu 24.04 / x86_64（gcc 13.3、cmake 3.28），用于交叉对比、
  sanitizer 以及封面/标签元数据验证（见第 9 节）
- 分支：`linux-native`，宿主/ARM 同一份源码
- 真实素材：板载 USB 存储中的 MP3/FLAC/M4A/OGG/Opus/AAC（2647 个 MP3、403 个 FLAC…）

本文件记录**真实音乐文件**上的解码正确性、性能、seek 与已知限制；合成正弦测试见
`tests/smoke.sh` / `tests/compare_pcm.sh`。

## 0. 真实文件抽检

从板载 USB 存储随机抽取 20 个 MP3、10 个 FLAC，加上全部 17 个 M4A 和全部
OGG/Opus/AAC 文件，共 **52 个真实文件**，在 RK3506 上用 ALSA `null` 完整解码：

```text
sample total=52 fail=0
```

即 52/52 全部正常进入 EOS，无解码失败。下面的表格是其中代表性文件的精确对比。

---

## 1. 正确性：无损格式

FLAC 与 `flac -d --force-raw-format` 的参考 PCM 逐字节比较：

| 文件 | 参数 | 解码字节数 | 结果 |
|---|---|---|---|
| `Elektronomia - Collide_SQ.flac` | 44.1 kHz / 2ch / 16-bit / 221.5 s | 39,080,232 | **IDENTICAL** |
| `夜与破晓的誓刃.flac`（文件被截断） | 48 kHz / 2ch / 24-bit / 头部 190.0 s，实际 106.15 s | 30,572,544 | **IDENTICAL**（与 `flac` 的部分解码结果一致） |

说明：第二个文件本身不完整（STREAMINFO 声明 9120379 samples，文件只到约 5.1M
samples），`flac` 自己也会报 `ERROR while decoding data`，但两者输出的 PCM 完全一致。
本库会记录 `LOST_SYNC/BAD_HEADER` 警告后按 EOS 结束，`get_duration_ms()` 仍返回头部
声明的 190007 ms。

---

## 2. 正确性：有损格式（对比 ffmpeg）

两路 PCM 都解码为 s16le 后按采样点比较（`tests/pcm_compare.c`）。
`max_diff` 是最大绝对样点差（满量程 32767），SNR 以 ffmpeg 输出为参考。

| 文件 | 格式/参数 | 采样数（本库/参考） | max_diff | SNR | 相关系数 |
|---|---|---|---|---|---|
| `pno-cs.mp3` | MP3 48 kHz 20.040 s | 1,923,840 / 1,923,840 | 1 | 82.15 dB | 1.000000 |
| `「未行之路」空_荧版.mp3` | MP3 44.1 kHz 85.0 s | 7,494,912 / 7,497,216 | 1 | 87.80 dB | 1.000000 |
| `「轻涟」唢呐版.aac` | AAC-LC 48 kHz 149.120 s | 14,315,520 / 14,315,520 | 2251 | 54.85 dB | 0.999998 |
| `【2026茜特菈莉生日会】和你.opus`（199 s 片段） | Opus 48 kHz | 19,101,456 / 19,101,456 | 18 | 70.31 dB | 1.000000 |

结论：

- MP3 与 ffmpeg 的差异只有 ±1 LSB（不同解码器的舍入），可视为听感一致；
- AAC 是不同实现（helix vs ffmpeg），相关系数 0.999998、SNR 54.85 dB，长度完全一致；
- Opus 长度完全一致，最大差 18 LSB。

第二个 MP3 少 1152 个采样点（一个 MP3 帧，26 ms），是无 Xing/Info 头的文件在
EOF 处丢最后一帧；静音/尾帧场景影响很小。

### 跨架构一致性

同一文件在 x86_64 主机与 RK3506 ARM 上解码，raw PCM 的 SHA-256 完全相同：

| 文件 | SHA-256 |
|---|---|
| `pno-cs.mp3` | `64e186bc…204e8a` |
| `「未行之路」空_荧版.mp3` | `d6f5e998…f4611434` |
| `「轻涟」唢呐版.aac` | `7d6002a6…b03614b` |

---

## 3. 性能（NULL ALSA 输出，纯解码 + 写出）

NULL 设备不做实时节流，因此 `elapsed` 近似纯 CPU 解码时间；`speed = duration / elapsed`。

| 文件 | 时长 | 解码耗时 | 实时倍率 |
|---|---|---|---|
| `中文测试.mp3`（44.1k） | 155.454 s | 2383 ms | 65.2× |
| `pno-cs.mp3`（48k） | 20.040 s | 373 ms | 53.7× |
| `「未行之路」…mp3`（44.1k） | 84.976 s | 2127 ms | 40.0× |
| `Elektronomia - Collide_SQ.flac`（16-bit） | 221.543 s | 9056 ms | 24.5× |
| 24-bit/48k FLAC（实际 106.15 s） | 106.154 s | 5440 ms | 19.5× |
| `「轻涟」唢呐版.aac`（48k） | 149.120 s | 2278 ms | 65.5× |
| `【…】和你.m4a`（48k） | 237.035 s | 5790 ms | 40.9× |
| `【…】和你.ogg`（48k） | 237.013 s | 4990 ms | 47.5× |
| `【…】和你.opus`（48k） | 237.013 s | 12810 ms | 18.5× |
| Blue Archive `01 - Quintilis Abydos.m4a` | 125.525 s | 2683 ms | 46.8× |

最慢的 Opus 也有 18.5× 实时余量；真实 ALSA 播放时未观察到 underrun。

---

## 4. 真实 ALSA 播放

| 文件 | 设备/参数 | 结果 |
|---|---|---|
| 24-bit/48k FLAC | `plughw:0,0`，3 s | 位置 1.0 s→2.0 s→3.0 s，正常停止 |
| 16-bit/44.1k FLAC，seek 60 s | `plughw:0,0`，3 s | 60.0 s→63.0 s，seek 后丢弃旧缓冲 |
| MP3 48k | `plughw:0,0`，3 s | 位置按实时推进 |
| Opus 48k / OGG 48k | `plughw:0,0`，3 s | 位置按实时推进 |

---

## 5. seek 支持矩阵（真实文件）

| 格式 | seek 60 s | 备注 |
|---|---|---|
| FLAC | ✅ | 采样级精确 |
| M4A | ✅ | 容器索引 |
| OGG Vorbis | ✅ | 容器索引 |
| Opus | ✅ | 容器索引 |
| MP3（有 Xing/Info） | ✅ | `中文测试.mp3` 落到 63.2 s |
| MP3（无 Xing/Info） | ❌ `rc=4` | 无 TOC、无平均码率，无法定位 |
| AAC（ADTS） | ❌ `rc=4` | 纯顺序流，无索引 |

`rc=4` 对应解码器内部 `AUDIO_ERR_IO`；`espaudiocore_seek_ms()` 会把它映射为负
错误码返回。播放不受影响，只是不能跳转。

---

## 6. 内存/未定义行为检查

- **AddressSanitizer**（10 个合成文件 + 4 个真实文件 + selftest）：
  未发现 use-after-free / buffer overflow / leak。
- **UBSan**：本库自有代码在修复了 PCM 对齐中的有符号左移后不再报告；第三方库仍有
  大量 `left shift of negative value`、AVPack 的 misaligned load 等历史问题，属于
  上游实现，输出正确且已在 master 上存在。

---

## 7. 已知限制（非本分支引入）

1. **无 Xing/Info 的 MP3**：`duration=-1`、seek 失败；解码长度正确（可能少最后一帧）。
2. **ADTS AAC**：duration 未知、seek 不支持；实际解码长度正确（例如
   `「轻涟」唢呐版.aac` 为 149.12 s，ffprobe 的 140.45 s 是估算误差）。
3. **被截断的 FLAC**：`get_duration_ms()` 使用 STREAMINFO 的总样本数，可能与实际
   数据长度不一致；本库按 EOS 结束并打印警告，参考 `flac` 同样只能解出部分数据。
4. 真实 WavPack 文件未找到，WavPack 只做了合成文件验证。
5. 第三方库的 UBSan 报告不影响当前 GCC/ARM 的结果，但严格来说属于上游 UB。

---

## 8. 复现

```bash
./scripts/build.sh
./scripts/build.sh --cross

# 合成素材
./tests/gen_assets.sh /path/to/ffmpeg tests/assets
./tests/smoke.sh ~/espaudiocore-linux/build-host/eac_play tests/assets
./tests/compare_pcm.sh ~/espaudiocore-linux/build-host/eac_play tests/assets

# 封面/标签（需要 mutagen：pip install mutagen）
python3 tests/gen_cover_assets.py /path/to/ffmpeg tests/assets
./tests/cover_check.sh ~/espaudiocore-linux/build-host/meta_dump tests/assets

# 有损格式对比（需要自己准备 raw PCM 参考）
~/espaudiocore-linux/build-host/pcm_compare ours.pcm ref.pcm 2 48000

# 板端真实文件
./scripts/board_test.sh --alsa
```

`eac_play` 新增 `--seek <ms>`；`--seconds` 现在表示“从 seek 点起再播放 N 秒”。
`meta_dump` 打印解码器上报的每一条元数据（文本值、图片 MIME/长度/签名），
用于没有音频设备时校验封面解析。

---

## 9. master 封面元数据同步验证（WSL2 x86_64）

`master` 的 `ab2cec9`（WAV/Vorbis/Opus 封面元数据）已同步到本分支；`4c14a43`
（WAVE_FORMAT_EXTENSIBLE）在本分支的 Linux 重构 `2c80314` 中已存在。素材由
ffmpeg 8.1 生成音频、mutagen 写入标签（`tests/gen_cover_assets.py`）。

| 素材 | 布局 | 结果 |
|---|---|---|
| `t_cover.wav` | `fmt`/`LIST`/`data`/**`id3 `**（尾部） | `APIC` image/jpeg 248 B（`pic_type=3`），`TIT2`/`TPE1` 文本 |
| `t_cover_pre.wav` | **`id3 `** 在 `data` 之前 | 同上 |
| `t_list.wav` | `LIST/INFO`：`INAM`/`IART`/`IPRD` | `Title`/`Artist`/`Album` 三条文本 |
| `t_cover.flac` | FLAC `PICTURE` 块 | `PICTURE` image/jpeg |
| `t_cover.ogg` | `METADATA_BLOCK_PICTURE`（base64） | `PICTURE` image/jpeg + `TITLE` 文本 |
| `t_cover.opus` | `METADATA_BLOCK_PICTURE`（base64） | `PICTURE` image/jpeg |
| `t_legacy.opus` | 旧式 `COVERART` + `COVERARTMIME` | `PICTURE` image/png |
| `t_badpic.ogg` | 非法 base64 + 非图片 `COVERART` | 跳过，不崩溃，无 `PICTURE` |

其他结论：

- **PCM 无回归**：同步前后的二进制对同一批素材（10 个合成文件、8 个标签变体
  各 16/24-bit、24-bit 源、4 个真实文件）输出**逐字节一致**；
  `compare_pcm.sh` 的 5 项仍与 ffmpeg 参考完全一致。
- **24-bit WAVE_FORMAT_EXTENSIBLE**：`t24.wav`（`0xFFFE`，SubFormat `0x0001`）
  仍按 24-bit PCM 解码，PCM 与 ffmpeg 一致。
- **seek**：带尾部 `id3 ` chunk 的 WAV，`--seek 1500` 后的 PCM 与参考从
  264600 字节处开始的尾部逐字节一致。
- **流式源**：`begin_stream_rb`（ring buffer 输入，不可 seek）能解码 WAV 并
  解析 `data` 之前的 `LIST/INFO`，PCM 一致；音频之后的 `id3 ` 不解析（预期）。
- **sanitizer**：ASan（`detect_leaks=1`）跑完全部封面素材、10 个合成素材、
  selftest 和 4 个真实文件，无错误/泄漏；11 种截断长度的 WAV 无崩溃。
  UBSan 在本分支自有代码中无报告，仍有 6 条来自 vendored libogg/libvorbis
  （与第 6 节记录的既有问题相同）。
- **与 master 实现的差异**：master 的 chunk 扫描遇到 `data` 即停止，因此
  mutagen/ffmpeg 常见的“`id3 ` 在音频之后”布局取不到封面；本分支在可 seek 的
  源上跳过音频负载继续扫描尾部 chunk（流式源仍在 `data` 处停止）。

复现：

```bash
python3 tests/gen_cover_assets.py tests/assets          # 需要 mutagen
./tests/cover_check.sh ~/espaudiocore-linux/build-host/meta_dump tests/assets
```

---

## 10. ARM NEON 解码端 LPC restore（libFLAC）

**背景**：libFLAC 1.5.0 的 `lpc_intrin_neon.c` 只有编码端代码
（`FLAC__lpc_compute_autocorrelation_intrin_neon_lag_*`、
`FLAC__lpc_compute_residual_from_qlp_coefficients*_intrin_neon`），解码端热路径
`FLAC__lpc_restore_signal()` / `_wide()` 在 1.5.0 里仍是纯 C（`stream_decoder.c`
只调用 C 版本）。因此本分支新增 `lib/libflac/lpc_intrin_neon_restore.c`，按
`lpc_intrin_xtensa.c` 的桥接约定实现解码端 NEON 内核，并用 CMake 选项
`ESPAUDIOCORE_FLAC_ARM_NEON`（**默认 OFF**，仅 arm 目标）接入。

**算法**：每次产出 4 个输出。已知样本（tap `j >= k`）用矢量累加（lane k 的
前 3 个 tap 用掩码排除块内未计算的输出）；块内三角依赖再用 3 个标量点积解开。
32-bit 路径用 2 条累加链、64-bit（wide）路径用 4 条累加链以掩盖 VMLA/VMLAL
延迟；`data_len % 4` 的尾部走标量。文件单独用 `-mfpu=neon-vfpv4` 编译，其余
代码 FPU 不变（保持 hard-float ABI）。

**验证**（WSL2 x86_64 + `qemu-arm-static`，ARMv7 NEON）：

| 测试 | 结果 |
|---|---|
| 随机内核测试：order 1..32 × q 0..31 × len 1..64 × 32/64-bit | 124,928 例，0 失败（len<4 的 6144 例按设计交回 C） |
| 经 libFLAC hook 的函数级测试 | 0 失败 |
| `t.flac`(16-bit)、`t24.flac`(24-bit)、`long.flac`(149 s 16-bit)、`long24.flac`(149 s 24-bit) | NEON 与 C 输出**逐字节一致**，且都等于 ffmpeg 参考 |
| hook 是否进入解码路径 | `lpc.c.o` 中存在 `R_ARM_THM_CALL` 到两个内核 |
| x86_64 主机构建 | NEON 文件编译为空，FLAC PCM 仍与 ffmpeg 逐字节一致 |

### 10.1 RK3506 实测（2026-12-03，192.168.101.12）

板卡：RK3506J，3×Cortex-A7 @1.2 GHz（`neon vfpv4`），Linux 6.1.118；
`taskset -c 2`，两种构建交替各 7 次，取稳定后的中位数；解码 149.12 s 音乐到
`/dev/null`（`--raw-out /dev/null`，纯解码，无 ALSA 节流）。

**整文件解码**（real 秒，越小越好）：

| 文件 | C（默认） | NEON | 结论 |
|---|---|---|---|
| `long.flac` 16-bit | **1.955 s**（76× 实时） | 2.253 s（66×） | NEON 慢 15% |
| `long24.flac` 24-bit | **2.278 s** | 2.595 s | NEON 慢 14% |

**LPC restore 微基准**（`FLAC__lpc_restore_signal`，BLOCK=4096，µs/call）：

| order | 32-bit C | 32-bit NEON | 64-bit C | 64-bit NEON |
|---|---|---|---|---|
| 4 | **29.8** | 115.1 (3.9×慢) | **54.6** | 150.4 (2.8×慢) |
| 8 | **91.9** | 150.0 (1.6×慢) | **119.6** | 189.9 (1.6×慢) |
| 12 | **151.4** | 181.5 (1.2×慢) | **180.2** | 229.5 (1.3×慢) |
| 16 | 221.7 | **213.1** (1.04×快) | **252.6** | 264.8 (1.05×慢) |
| 32 | 429.7 | **339.7** (1.27×快) | 460.5 | **406.6** (1.13×快) |

**结论**：Cortex-A7 的 NEON 只有 64-bit 数据通路，而 FLAC 常用 LPC 阶数
（4–12）的标量 C 已经由 GCC 完全展开、可双发射；NEON 内核的矢量装载/广播/
归约开销在这些阶数上占主导，只有 order≥16（32-bit）/ order≥32（wide）才反超。
FLAC 编码器选出的阶数绝大多数 ≤12，所以整机解码反而慢 14–15%。

因此该内核**默认关闭**，仅作为 A53/A55 等 128-bit NEON 核的实验选项；板端
复测方法：

```bash
# 仅板端 A/B：
cmake -S src -B build-arm-neon -DCMAKE_TOOLCHAIN_FILE=src/cmake/toolchain-rk3506.cmake \
      -DCMAKE_BUILD_TYPE=Release -DESPAUDIOCORE_FLAC_ARM_NEON=ON
cmake --build build-arm-neon -j
# 两种构建各跑 3 次：
taskset -c 2 ./eac_play /path/24bit.flac --raw-out /dev/null --bits 24 -q
```

正确性：板端两种构建的 PCM md5 与 x86 ffmpeg 参考完全一致
（`long.flac` = `78e1ecac…`，`long24.flac` = `9b7847ae…`）。


若板上无收益，或目标 CPU 无 NEON（ARMv6 等），用
`-DESPAUDIOCORE_FLAC_ARM_NEON=OFF` 关闭。

---

## 11. libopus ARM NEON 实验（RK3506）

**上游情况**（libopus 1.3.1，与 vendored 版本一致；1.5.2/1.6.1 相同）：
in-tree 的 ARM NEON 只有 celt 的 `celt_inner_prod`/`dual_inner_prod`/
`xcorr_kernel`（intrinsics）和 silk 的 `biquad_alt`/`LPC_inv_pred_gain`/
`NSQ`（intrinsics，后两者偏编码端）。**FFT/MDCT 的 NEON 只存在于 NE10 外部库**
（`HAVE_ARM_NE10`，`celt/arm/celt_fft_ne10.c`），而 FFT+MDCT 占 Opus 解码
约 28%，`decode_pulses` 另占 15%——这些都没有 in-tree NEON。

**本次集成**：从 libopus 1.3.1 取 `celt/arm/{celt_neon_intr.c,
pitch_neon_intr.c,armcpu.h,pitch_arm.h}` 与 `silk/arm/*`、`silk/fixed/arm/*`
的 NEON intrinsics；用 `OPUS_ARM_MAY_HAVE_NEON_INTR` +
`OPUS_ARM_PRESUME_NEON_INTR` 在编译期绑定（无 RTCD），NEON 文件单独
`-mfpu=neon-vfpv4`。CMake 选项 `ESPAUDIOCORE_OPUS_ARM_NEON`（**默认 OFF**）。
注意这些 vendored 文件需要把 `#include "config.h"` 改成相对路径
（`../../config.h`），否则会命中 include 路径里更早的 `libflac/config.h`。

**板端 A/B**（RK3506J，`taskset -c 2`，交替 7 次中位数；`long.opus` 239.8 s
解码到 `/dev/null`）：

| 构建 | real | user | sys |
|---|---|---|---|
| 默认（C） | 5.159 s | 4.398 s | 0.56 s |
| libopus NEON | **5.123 s** | **4.301 s** | 0.60 s |

即墙钟 +0.7%、用户态 CPU +2.3%。输出与默认构建**逐位一致**
（md5 `d518c43f…`）。

**结论**：收益接近噪声，原因是热点（FFT/MDCT/decode_pulses）没有可用的
in-tree NEON；要明显提速只能引入 NE10 或自写 FFT/MDCT NEON，而 Cortex-A7
的 64-bit NEON 通路收益有限（参见第 10 节 FLAC 的结果）。因此该选项保持
默认关闭，仅作为其他 ARM 核的实验开关。


