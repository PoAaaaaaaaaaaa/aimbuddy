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