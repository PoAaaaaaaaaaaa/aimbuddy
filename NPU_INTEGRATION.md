# NPU 路线集成说明（V11 + ONNX Runtime / QNN）

本文对应一次改动：**把默认模型从 V10（NCNN）换成 V11（ONNX），并把推理切到 Hexagon NPU**。
机型前提：SM8650P / HTP v75（`soc_id` 577）。换到别的 SoC 会**自动退回 CPU**，不会崩。

---

## 一、为什么值得换

| 路径 | 单帧 | FPS |
|---|---|---|
| V10 + NCNN（Vulkan/CPU） | 约 10–22 ms 量级 | 数十 |
| **V11 + ONNX Runtime + QNN / HTP v75** | **0.84–0.93 ms** | **≈1100** |

本机实测（原生程序，非估算）：float32 ONNX = 0.84 ms，W8A16 QDQ = 0.93 ms。
推理已不再是瓶颈，端到端延迟由采集与显示主导。

---

## 二、改了哪些文件

### C++（新增）

| 文件 | 作用 |
|---|---|
| `app/src/main/cpp/ort/onnxruntime_c_api.h` 等 4 个头 | ORT 1.29 的 C API 头（随工程走，不引 gradle 依赖） |
| `detector/ort_runtime.{h,cpp}` | `dlopen` `libonnxruntime.so`；用 `dladdr` 推出 nativeLibDir，QNN 路径从它拼出来 |
| `detector/ort_detector.{h,cpp}` | `Detector` 的第四个实现：QNN 优先、失败回落 CPU EP；`backendName()` 会如实显示 `NPU (QNN)` 或 `CPU (ORT)` |

### C++（修改）

- `detector/detector.h` — `ModelFormat` 增加 `kOnnx = 2`
- `detector/detector.cpp` — `modelFormatFromCode` 认 2
- `detector/detector_factory.cpp` — 注册 `OrtDetector`
- `CMakeLists.txt` — 加两个源文件

### Kotlin（修改）

- `ModelFiles.kt` — 新增 `Onnx(path)`，`formatCode = 2`
- `ModelCatalog.kt` — `KEY_ONNX_PATH` 的读写
- `ui/AppViewModel.kt` — `.onnx` 导入分支（`ONNX_SUFFIX`）
- `BundledModel.kt` — 内建模型改成 `robot-range-v11`（`model.onnx` + `model.json`），V10 进 `retired`；新增 `modelFile()` / `weightsFile()` 与 `modelFilesIn()`，让内建流程不再假定 NCNN 的 param+bin
- `res/values/strings.xml` — `models_import_unreadable_onnx`

### 资源

- `app/src/main/assets/models/robot-range-v11/model.onnx`（12,651,365 B，sha256 `9fbb6de3…`）
- `app/src/main/assets/models/robot-range-v11/model.json`（320 B，`roles: ["body","ignore"]`，`inputSize: 384`）
- `app/src/main/jniLibs/arm64-v8a/`：`libonnxruntime.so` + 6 个 QAIRT 2.46 库
- `app/build.gradle` — `keepDebugSymbols += ['**/libQnnHtpV75Skel.so']`

---

## 三、为什么这些库必须打进 APK

1. **不能依赖 `/vendor/lib64`**。本机自带的 QNN 是 2.21/2.20，ORT 1.29 的 QNN EP 要求 ≥2.28，
   拿 vendor 库会得到 `Unable to find a valid interface`，然后**静默全量回落 CPU**（不报错，只是慢 24 倍）。
2. **不能放在 filesDir 里 dlopen**。targetSdk≥29 起，应用不能从可写数据目录加载 so。
   所以只能进 `jniLibs/arm64-v8a/`，安装后由 `nativeLibraryDir` 提供绝对路径。
3. `libQnnHtpPrepare.so` 必须有。缺了它，每个算子都会在 `backendValidateOpConfig` 上报 1008，
   而 ORT 表面给出的却是 "com.ms.internal.nhwc was inserted … but was not selected by that EP" 这种误导性错误。
4. `libQnnHtpV75Skel.so` 是 **32 位 Hexagon DSP 库**，由 FastRPC 推给 DSP，不由 linker 加载。
   所以给它加了 `keepDebugSymbols`，避免被主机的 strip 处理。

体积代价：jniLibs ≈ 138 MB（其中 prepare 86 MB），模型 12.6 MB。
想瘦身见第六节。

---

## 四、运行时行为

- `load()` 先试 QNN：`backend_path = nativeLibDir + "/libQnnHtp.so"`，`htp_arch=75`、`soc_model=57`、
  `enable_htp_fp16_precision=0`、`graph_finalization_opt=3`、`performance_mode=burst`。
  同时把 `ADSP_LIBRARY_PATH` 设成 `nativeLibDir;/vendor/lib64;/vendor/lib/rfsa/adsp`，
  让 DSP 侧 skeleton 从 APK 里那份加载，vendor 路径仅作兜底。
- 任何一步失败 → 用 CPU EP 重建 session，`backendName()` 显示 `CPU (ORT)`。**不会静默假装在 NPU 上**。
- 首次建 session 约 **0.7 s**（DSP 上编译图）。调用方必须放到工作线程，否则首帧卡顿。
- 输入按 `[1,384,384,3]` float、值域 0..1、交错排布写入（复用 `InputWriter`，与 LiteRT 路径同一套表查找）。
  ROI 是正方形，所以只做一次双线性缩小，**没有 letterbox**。
- 输出 `[1,6,3024]`：`cx,cy,w,h` 是 **0..384 像素**（不是 0..1），后两通道是 enemy / teammate 分数。
  `inferDecodeSpec` 靠数值范围自动判定像素域，`roles: ["body","ignore"]` 让 teammate 不参与瞄准。

---

## 五、已验证到什么程度

### 编译
新加的 4 个 `.cpp` 用 NDK 工具链逐个 `-fsyntax-only -Wall -Wextra` 通过，零警告。
把 `OrtDetector` + `model_tensors` + `detection_decoder` + 测试 main 一起链接成原生可执行，在真机跑通。

### 数值
同一张合成图，C++ / NPU 与 Python / CPU 参考对比：

| | NPU（C++ OrtDetector） | CPU（Python 参考） |
|---|---|---|
| 最高框中心 | (93.87, 150.51) | (93.99, 150.46) |
| 宽高 | 67.69 × 147.75 | 67.84 × 147.83 |
| 分数 | 0.00293 | 0.00280 |

误差 ≤ 0.15 px，属 NPU 定点化的正常量级。**预处理、推理、解码三段都对上了。**

### 修掉的一个真 bug
`CastTypeInfoToTensorInfo` 返回的是 `OrtTypeInfo` **借用**的指针，最初代码把它当独立对象 `Release`，
导致 ORT 内部直接 `SIGABRT`。现在只释放 `OrtTypeInfo`，`GetTensorTypeAndShape` 返回的那个才单独释放。
（这个 bug 只有真跑起来才会暴露，静态检查发现不了。）

### 修掉的第二个 bug：静默回退被谎报成 NPU

**这是最危险的一个**：它不报错，只是慢 20 倍，而读数还显示 "NPU (QNN)"。

原因：`AppendExecutionProvider` 只负责注册。当 QNN 后端启动失败（QAIRT 太旧 / DSP 拒绝该图）时，
`CreateSession` **仍然成功返回**，ORT 把所有节点静默留给 CPU：

```
[E] qnn_execution_provider.cc:1046 GetCapability  QNN SetupBackend failed
    Unable to find a valid interface for libQnnHtp.so
```

而旧代码把 `onNpu_ = true` 建立在"provider 被注册过"之上，于是用了 `/vendor/lib64`（2.21）的机器会：
报告 `NPU (QNN)`，实际 64 ms/帧。

**修法**：C API 没有 `SessionGetProviders`（那是 C++/Java 的），所以改用唯一不会说谎的裁判——时钟。

```cpp
bool OrtDetector::confirmNpuByTiming() {
    // 跑 3 次取最快（首次含 DSP finalize）
    // 阈值 5 ms：本模型 NPU ≈ 0.86 ms，CPU ≈ 60 ms，中间没有落点
    if (best > kMaxNpuMs) { npuUnavailableReason_ = "..."; onNpu_ = false; return false; }
}
```

配套：
- `onNpu_` 只在计时通过后置位；`load()` 里放在 `learnOutput` **之后**（计时会覆写 slot 0 的探针结果）。
- 新增 `Detector::backendNote()`，pipeline 存进 `Stats::backendNote`，ImGui 的 Info 页显示。
- `configureQnn()` 前置检查 `libQnnHtpPrepare.so`，缺了就不注册 QNN，避免污染 backend manager。
- `unload()` / `unloadModel()` 都清空 note，避免切换模型后残留旧原因。

**修复前后实测对比**：

| 场景 | 修复前 | 修复后 | 原因文本 |
|---|---|---|---|
| QAIRT 2.46 齐备 | `NPU (QNN)` 0.86 ms | `NPU (QNN)` 0.86 ms | （空） |
| **vendor 2.21** | **`NPU (QNN)` 64 ms（谎报）** | **`CPU (ORT)` 60 ms** | `the DSP accepted no part of the graph (59.0 ms a frame)` |
| 缺 `libQnnHtp.so` | `CPU (ORT)` | `CPU (ORT)` | `no QAIRT backend at <path>` |
| 缺 `libQnnHtpPrepare.so` | `CPU (ORT)` | `CPU (ORT)` | `no QNN graph compiler at <path>` |

连续 3 次运行：0.864 / 0.862 / 0.860 ms，稳定。

### 修掉的第三个 bug：探针在 UI 线程测出了 81 ms

上一个修复引入了计时探针，但把它放在了 `load()` 里，而 `load()` 是在**主线程**被调用的
（玩家选模型 → ViewModel → JNI → `loadModel()`）。那一刻界面正在绘制，主线程的时钟测到的是"屏幕有多忙"，
不是"网络有多快"，于是读出 **81 ms**，把本来跑在 DSP 上的图误判成 CPU，NPU 被白白丢掉。

**症状**：读数显示 `the DSP accepted no part of the graph (81.1 ms a frame)`，帧率比纯 CPU 还低。
**关键线索**：81 ms 比"根本没用 NPU"的 60 ms *还慢* —— 说明测的不是推理，是线程争用。

修法三管齐下：

1. **把探针移到 `chooseBackend()`**。pipeline 在**自己的线程**上、首帧之前调用它，
   这才是"将来跑推理的那个线程"。`load()` 只记录 `requestedNpu_`，不下结论。
2. **改判中位数，运行 7 次**（丢掉首次 DSP finalize）。取最快会被一次侥幸骗过，取中位数才稳。
3. **阈值放到 15 ms**：NPU ≈0.86 ms，CPU ≈60–70 ms。要让判定出错，测量得错一个数量级。

**全核打满条件下的验证**（模拟 UI 线程繁忙，正是导致 81 ms 的环境）：

| 条件 | 判定 | 耗时 |
|---|---|---|
| 空载 | `NPU (QNN)` | 0.858 ms |
| 8 核全部 busy-loop | **`NPU (QNN)`（修好了）** | 1.216 ms |
| vendor 2.21 | `CPU (ORT)` | 71.4 ms |
| 缺 backend | `CPU (ORT)` | 64.5 ms |

旧版在第二行必然误判成 CPU。

### 修掉的第四个 bug：app 进程里 QAIRT 的依赖根本没加载起来

这才是三次修复之后仍然报 `the DSP accepted no part of the graph` 的原因。

**先说一个被推翻的结论。** 上一轮我把 `soc_model` 硬编码成 `57`（真值 `577`）判成根因。
方向是对的——它确实是 bug，也确实修了——但**它不是这次的病因**：改成读设备值之后，
耗时纹丝不动。下面才是。

**决定性观测。** 让 app 加载模型并失败，然后立刻读它的内存映射：

```
mapped:  .../lib/arm64/libQnnHtp.so          ← 加载了
mapped:  .../lib/arm64/libonnxruntime.so     ← 加载了
mapped:  libQnnSystem.so                     ← 没有
mapped:  libQnnHtpV75Stub.so                 ← 没有
open fd: (空)                                ← /dev/adsprpc-smd 从未打开
```

`libQnnHtp.so` 在，但**它的依赖一个都没在**，DSP 设备也从没被打开过。

**为什么**：`readelf -d libQnnHtp.so` 的 NEEDED 只有 `libc/libm/libdl/liblog`——
它对 `libQnnSystem.so` 和 `libQnnHtpV75Stub.so` 是**运行时按裸名字 dlopen** 的。
Android 应用进程的 linker namespace 不包含 app 自己的 `nativeLibraryDir`，
于是这两个查找要么失败，要么落到 `/vendor/lib64` 的 v2.21（低于 QNN provider 要求的 2.28）。
两种结局一样：backend 起不来 → provider 拒绝所有节点 → 图落 CPU → 报"没接受任何部分"。

**实测对照**（同一个 `m.onnx`，同一套选项，只换 `backend_path`）：

| `backend_path` | QAIRT | 耗时 | 实际在跑 |
|---|---|---|---|
| `/vendor/lib64` | 2.21 | **63.0 ms** | CPU |
| app 自己的目录 | 2.46 | **1.5 ms** | DSP ✅ |

**修法**：在 provider 开口之前，用绝对路径把这几份库先映射进本进程。
已映射的库就是链接器之后对裸名字返回的那一份，所以 vendor 抢不走，查找也不会落空。
实测：这一步之后 4 个裸名字 dlopen 全部返回与绝对路径相同的 handle（4/4）。

```cpp
for (const char* name : {"libQnnSystem.so", "libQnnHtpPrepare.so",
                         "libQnnHtpV75Stub.so", "libQnnHtp.so"}) {
    dlopen((dir + "/" + name).c_str(), RTLD_NOW | RTLD_GLOBAL);
}
// libQnnHtpV75Skel.so 故意不在列表里：它是 FastRPC 推给 DSP 的 Hexagon 镜像，本进程从不 dlopen 它。
```

**同一轮里一起修的：**

1. **`soc_model` 改为从 `/sys/devices/soc0/soc_id` 读**。它不是根因，但 `57` 确实是错的，
   换台机器就是真故障。读不到就省略该选项，让 provider 自己探测。
2. **`ADSP_LIBRARY_PATH` 只留 app 目录**，去掉 vendor 回退路径——DSP 侧 skel 也是同名双份。
3. **`dspChannelState()` 改用 `access()`**。原来 `stat()+S_ISREG` 在路径链有不可读目录时整个失败，
   把"在但读不到"和"根本不在"混成一句 UNREADABLE，正好抹掉它本该提供的信息。
4. **失败文本加上实际加载的 QAIRT 版本**（`loadedQairtIdentity()`）。
   原来只报 `backend <路径>`，而路径是"期望的"、不是"加载的"——这次排查最耗时的就是分不清这两者。

### 修掉的第五个 bug：`libcdsprpc.so` 在 app 的 namespace 里看不见

上面那个修复装包之后**只成功了一半**。进程 maps 从
「只有 `libQnnHtp.so`」变成了「`libQnnHtp.so` + `libQnnHtpPrepare.so` + `libQnnSystem.so`」——
预加载确实生效了。但 `libQnnHtpV75Stub.so` 仍然不在，DSP 设备仍然没打开。

**loader 自己给出了答案。** 因为预加载会给每个失败项打一行日志，这次它终于说了话：

```
libQnnHtpV75Stub.so did not open: dlopen failed: library "libcdsprpc.so" not found:
needed by .../libQnnHtpV75Stub.so in namespace clns-9
```

三件事一起说明白了：

- Stub 缺的是 **`libcdsprpc.so`**（FastRPC 用户态库），不是 QAIRT 自己的东西
- 那个库全系统只在 `/vendor/lib64` 有
- 查找发生在 **`clns-9`** —— ART 为 apk 动态建的 classloader namespace，它的搜索路径不含 `/vendor/lib64`

**为什么之前的测试全都没发现**：我在 shell 里跑的每一个探针——包括切到 app 的 uid 10387 跑的——
`dlopen("libcdsprpc.so")` 都成功。因为 shell 进程用的是 `namespace.default`，看得见 vendor；
`clns-9` 是运行时为 apk 建的，shell 里造不出来。这一度让我以为是文件、权限或依赖的问题，
来回验证了三轮，其实都不对。

**修法两处，一正一辅**：

```xml
<!-- AndroidManifest.xml，正解：把该库显式挂进 app 的 namespace -->
<uses-native-library android:name="libcdsprpc.so" android:required="false"/>
```

```cpp
// configureQnn()，兜底：绝对路径 dlopen 不查 namespace 搜索路径
dlopen("/vendor/lib64/libcdsprpc.so", RTLD_NOW | RTLD_GLOBAL);
```

`uses-native-library` 是 Android 的标准机制，也是这件事该用的工具——文件里原本就有
`libOpenCL.so` 等四条同样的声明，只是漏了 FastRPC 这一条。绝对路径加载是保险，
覆盖那些 manifest 还没更新的安装。

**不能**把 `libcdsprpc.so` 拷进 app 目录：它自己 NEEDED 12 个库
（`libhidlbase`、`libutils`、`libcutils`、`vendor.qti.hardware.dsp@1.0`、`libvmmem`…），
全是 vendor HAL，拷进去会连带一片且版本对不上。

**同样修掉的诊断问题**：`cdsp state unknown` 在 app 里其实永远是"读不到"——
`/sys/class/remoteproc` 的标签是 `vendor_sysfs_ssr`，`untrusted_app` 没有读权限。
现在它直说 `cdsp state unreadable (SELinux)`，不再假装自己查过一个它根本没看到的状态。

---

## 七、NPU 起来之后：164 ms 的画面延迟

推理降到 1~2 ms 之后，读数变成 `164 ms (NPU (QNN))`——网络不再是瓶颈，**抓帧成了瓶颈**。
这一段与 NPU 无关，是修好 NPU 之后才暴露出来的。

**量出来的三个数**（本机 SM8650 / Android 14 / 1600x2560）：

| 测量 | 结果 |
|---|---|
| `screencap` 单帧（raw） | **116 / 122 / 131 ms** |
| `screencap` 单帧（PNG） | 336 ms |
| `screenrecord --help` 里有没有 `output-format` | **没有** |

**因果链**：`root_capture.cpp` 先试流式路线（`screenrecord` 启动一次、持续输出 raw 帧），
失败才回落到 `screencap`（每帧一个进程：fork、exec、动态链接、binder 线程池、合成、写 16 MB）。

而 `ScreenrecordSource::start()` 是这样启动它的：

```cpp
::execl(path, "screenrecord", "--output-format=raw-frames", "--size", size, "--time-limit", "0", "-", …);
```

这台机器上的 `screenrecord` 是 **v1.4**，`--help` 只有 1130 字节，
列出的选项是 `--size`、`--bit-rate`、`--bugreport`、`--time-limit`、`--display-id`、`--verbose`、
`--version`——**没有 `--output-format`**。传了不认识的参数，它打印 usage 并退出 2，一帧都不写。
于是流式路线静默失败 → 回落 `screencap` → 164 ms。

**修法**：

1. **启动前先问一句**。`supportsRawFrames()` 跑一次 `screenrecord --help`，读它的文本找
   `output-format`。没有就不启动，并把原因带出去：
   `this phone's screenrecord has no --output-format (it cannot stream raw frames)`。
   代价是一个短暂子进程，换来的是"为什么慢"从沉默变成一句话。
2. **加 `--bit-rate 100M`**。`--raw-frames` 下这个值不是压缩预算（帧本来就是未压缩的），
   但 `screenrecord` 仍会按它建一个编码器，低码率会让编码器拖慢采集循环。

**要注意的**：这台机器上流式路线**依然用不了**——它的 `screenrecord` 根本不支持。
修完的效果是"明确告诉你用不了"，不是"变快了"。真正要提速得换路子：

- 改用 `MediaProjection` + `ImageReader`（不走 root，也不走外部进程，但需要录屏授权）
- 或让 helper 直接用 `SurfaceControl` / `eglPresentationTimeANDROID` 拉帧
- 或接受 `screencap`，把区域裁得更小（当前已是几千字节级别，但进程启动成本占比很大）

`grab` 那个读数就是为这件事准备的：读数上 `grab ≈ 120` 说明瓶颈在抓帧，
`grab` 小而不快才该去看推理。

---

## 六、怎么跑 / 怎么瘦身

```bash
./gradlew :app:assembleDebug
# 装好后：模型列表里应出现 “Robot Range V11”，Start 后读数应显示 NPU (QNN)
adb logcat | grep -E "ONNX Runtime|QNN|onnxruntime"
```

日志里出现这两行才算真的在 DSP 上跑：

```
ONNX Runtime 1.29.0 opened from /data/app/.../lib/arm64/libonnxruntime.so
remote_handle64_open: ... file:///libQnnHtpV75Skel.so ... on domain 3 (cdsp)
```

**想砍掉 86 MB 和 0.7 s 启动**：在能用的机器上预编译一次 EPContext，
App 里就只需要 `libQnnHtp.so / V75 / V75Skel / V75Stub / libQnnSystem.so`（≈30 MB），不需要 prepare。
生成方式（ORT 1.29，session config 而不是 provider option）：

```cpp
api->AddSessionConfigEntry(so, "ep.context_enable", "1");
api->AddSessionConfigEntry(so, "ep.context_file_path", "/data/local/tmp/v11_ctx.onnx");
api->AddSessionConfigEntry(so, "ep.context_embed_mode", "1");
api->AddSessionConfigEntry(so, "session.use_ort_model_bytes_directly", "1");
```

> 注意：context 有版本锁，生成方与加载方必须是同一个 QAIRT 版本（都用 2.46 即可）。
> 交付里的 `model_qnn_h75_ir13.onnx` 是 2.51 生成的，2.46 加载会报 `Qnn error 5000`。

---

## 七、已知限制

- `htp_arch=75` / `soc_model=57` 是给 SM8650P 写死的。换机型要么自动探测，要么改这两个值；
  改错不会崩，只会回落 CPU。
- teammate 是 `ignore` 类：`coveredByIgnored` 会让“队友挡在敌人前面”时敌人框被丢掉。
  这是刻意的语义，不是 bug；要改成 `body` 只需动 `BundledModel` 里的 `roles`。
- 模型只有 77/250 epoch（训练欠拟合），精度指标与推理路径无关。
- `V11Probe` 那个旧探针 APK 里缺 `libQnnHtpPrepare.so`，它的历史数据不可作为参照。