# sf_draw

独立的 Android / SurfaceFlinger 绘制框架，默认绘制官方 ImGui Demo，包含触摸输入、EGL/OpenGL ES 渲染、纹理、FreeType 字体和 SF 生命周期管理。

## 构建与产物

需要 Android NDK、CMake 3.27+ 和 Ninja，目标为 arm64-v8a / Android API 30+ / C++23。

```powershell
$env:ANDROID_NDK_HOME = '你的 Android NDK 目录'
cmake --preset android-release
cmake --build --preset android-release --parallel 10
```

Debug 使用 `android-debug`。如 Ninja 不在 PATH，可配置 `-DCMAKE_MAKE_PROGRAM=完整路径`。
依赖源码均收入 `third_party/`，默认不下载，也不需要原 `dfm-plus-gongyi` 工程。

运行只需构建目录内的两个文件：

| 文件 | 用途 |
| --- | --- |
| `sf_draw_loader` | 手机端启动器，负责加载、查询和停止。 |
| `libsf_draw.so` | 合体动态库，包含 SF 运行入口、触摸、Hook、合成、绘制及 FreeType。 |

默认构建还生成 `sf_draw_load_test`、`sf_draw_buffer_render` 和 `sf_draw_clock_reset` 校验/清理工具，以及内部静态库。设备运行不需要另行部署 FreeType 或 libc++_shared.so。

源码直接归入 `src/`；公共接口位于 `include/sf_draw/`；加载器及工具位于 `tools/`。没有 examples 或 sf_host 子工程，没有对应的示例开关，也不再生成 libsf_draw_probe.so。

## 运行

实验室设备需 root 和已加载的兼容 DFM 驱动。首次打开输入设备权限不足时，使用驱动现有的 SF 工作线程组授权接口。

```powershell
adb shell mkdir -p /data/local/tmp/sf_draw
adb push cmake-build-release/libsf_draw.so /data/local/tmp/sf_draw/
adb push cmake-build-release/sf_draw_loader /data/local/tmp/sf_draw/
adb shell chmod 755 /data/local/tmp/sf_draw/sf_draw_loader
adb shell "su -c '/data/local/tmp/sf_draw/sf_draw_loader'"
adb shell "su -c '/data/local/tmp/sf_draw/sf_draw_loader --sf-status'"
adb shell "su -c '/data/local/tmp/sf_draw/sf_draw_loader --sf-stop'"
```

无参数启动从加载器旁边读取 `libsf_draw.so`；也可指定 `--start /absolute/path/libsf_draw.so`。
首次加载将这一份库暂存为 `/data/.dfm_sf_随机值.so`，设置 system 属主与 system_lib_file 标签，调用 SF 内的 dlopen 后启动工作线程。SF 入口直接调用同库的绘制 API，没有第二次加载。交接结束后删除暂存文件。

停止会关闭触摸设备、恢复 Hook、停止渲染器并恢复合成状态。**合体库保留在 SF 中，不自卸载**，供后续启动复用。加载器完成工作后退出；SF 无须重启。
已驻留时复用当前库，不再次暂存文件；替换磁盘文件不会更新该 SF 进程中已加载的代码。更新合体库需要新的 SF 进程，启动器不会自行重启 SF。

与旧版迁移时，先用旧加载器停止旧会话。旧运行组件可保持停止态映射，框架会复用兼容的 Hook provider，并拒绝与旧活动会话同时启动。

`Ready` 表示初始化完成，`frames > 0` 表示已提交绘制。`sf-touch devices` 是输入设备数，`events` 是交付事件数，`pending` 是尚待处理的输入数。

## 触摸与字体

默认读取 Type-B 多点触屏，也支持带 BTN_TOUCH 的单点绝对坐标设备。每个设备使用自己的坐标范围，根据主显示逻辑尺寸和旋转映射；安装角度只参与绘制变换。运行时增量发现新设备，保留在线设备的解码状态和指针 ID；非主指针设备断开不会打断其他设备的拖动。

第一根手指控制 ImGui 指针，其他手指不会移动或释放它。支持按钮、复选框、窗口标题栏、滑块和滚动条操作。事件在 NewFrame 前送入，短按的按下与抬起不会被覆盖。队列容量受限，溢出、输入断开、丢失事件和显示变换会取消手势，取消不触发点击。SYN_DROPPED 后重新同步设备槽位，已经按住的手指需先抬起。

输入期间请求 SF 合成，并为抬起后的事件保留后续帧。当前与参考工程一致：**触摸会透传给下层应用**，不独占触屏。软键盘和文本输入法不属于这条 evdev 指针链路。

字体解析与光栅化统一使用 FreeType 2.14.3。默认固定加载 `/system/fonts/NotoSansCJK-Regular.ttc`，采用简体中文 face 2、25px。不会轮询其他系统字体或回退到 ImGui 内置字体；缺失或解析失败时启动失败。宿主显式指定 font_path 时也不回退。系统字体不打包，stb_image 仅用于 PNG/JPEG 解码。

## 接口与生命周期

[版本化 C API](include/sf_draw/sf_draw_api.h) 入口为 `sf_draw_get_api(1)`；合体库另导出 SF 的启动和控制入口。默认绘制内容在 [sf_draw_overlay.cpp](src/sf_draw_overlay.cpp)。

宿主检查函数表版本、大小和函数指针后，调用 start、设置显示变换、提交输入与 AHardwareBuffer。触摸使用逻辑显示坐标；submit_touch 和 get_input_state 是 ABI 1 尾部扩展，加载旧库时需检查 struct_size。输入积压或按住期间宿主应继续提交帧。ImGui 捕获标志供宿主决定路由，库不自行屏蔽系统事件。

缓冲区须为宿主持有的单层、非 protected RGBA8888/RGBX8888，usage 包含 GPU_COLOR_OUTPUT。输入 fence 借用且须保持有效到返回；输出 fence 由宿主转交、等待或关闭。

| 返回值 | 处理 |
| --- | --- |
| UNCHANGED | 未写入目标，继续遵守原输入 fence。 |
| SUBMITTED | 输出新完成 fence，消费者必须等待。 |
| COMPLETE | 写入已完成，没有输出 fence。 |
| FAILED | 完成状态未知，禁止呈现或复用缓冲区，停止提交并处理失败。 |

框架不清空宿主目标，也不调用 eglSwapBuffers。宿主负责每帧原图准备与呈现顺序，避免重复叠加半透明内容。接口等待渲染线程提交命令，不保证硬实时返回；每个库实例只支持一个渲染会话和一组显示配置。

仅使用 C API 的独立宿主，在阻止新调用且 stop 返回 OK 后可 dlclose；失败启动后也必须 stop。**经 SF 入口启动后必须通过加载器停止，并保留库映射**。清理失败时保留库及尚未确认释放的资源。

C++ 绘制开发可链接 sf_draw::core。回调在 NewFrame 与 Render 之间执行，不得递归调用 start/stop/renderBuffer。同一宿主不能同时链接静态绘制实现和加载动态绘制库。

## 验证

`tools/load_check.c` 校验实际动态库的 ABI、失败启动清理、绘制、fence、触摸接口、停止重启和卸载重载。`tools/buffer_render.cpp` 输出独立缓冲区图像。

2026-12-22 在 Redmi 23078RKD5C / Android 15 完成 Debug、Release 与全新目录构建及设备校验。真实 ImGui 控件测试覆盖短按、连点、多指、窗口/滑块/滚动条拖动、取消、队列溢出和重启；FreeType 固定字体的中文图像正常。SF 实测交付 226 个触摸事件，用户确认点击和拖动正常。合体库已通过 SF 绘制、停止和同一驻留实例再次启动验证，SF PID 保持 1099。

测试源码和日志位于 `cmake-build-debug/verification/`。正式 ROM 调用点、产品部署权限、多设备兼容性及长期稳定性仍需在目标产品中验证。第三方来源及许可见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
