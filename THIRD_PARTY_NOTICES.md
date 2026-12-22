# 第三方代码

| 组件 | 来源 / 版本 | 许可文本 | 使用方式 |
| --- | --- | --- | --- |
| Dear ImGui | [ocornut/imgui](https://github.com/ocornut/imgui/tree/8936b58fe26e8c3da834b8f60b06511d537b4c63)，v1.92.8 | [MIT](third_party/imgui/LICENSE.txt) | 本地源码，包含核心、官方 Demo、OpenGL3 和 FreeType backend。 |
| FreeType | [freetype/freetype](https://github.com/freetype/freetype/tree/0a0221a1347e2f1e07c395263540026e9a0aa7c7)，2.14.3 | [FTL](third_party/freetype/docs/FTL.TXT) / [GPLv2](third_party/freetype/docs/GPLv2.TXT)，本项目采用 FTL | 本地源码，静态链接，负责全部字体解析与光栅化。 |
| stb_image | [nothings/stb](https://github.com/nothings/stb)，原项目随附的 v2.29 | [头文件末尾完整许可](third_party/stb/stb_image.h) | 原文件保留，MIT / public-domain 双许可声明未改动。 |
| ShadowHook | [bytedance/android-inline-hook](https://github.com/bytedance/android-inline-hook/tree/854c775c2c3676e57a0f383597ebf420b5204161)，v2.0.1 | [MIT](third_party/shadowhook/LICENSE)；构建生成完整依赖 notice | 本地源码，供 SF 的 queueBuffer Hook 使用。 |
| XZ Embedded | [tukaani-project/xz-embedded](https://github.com/tukaani-project/xz-embedded/tree/ae63ae3a36ed01724674e8f3d750dc47bf125410) | [0BSD](third_party/xz-embedded/COPYING) | 本地源码，供 `.gnu_debugdata` 符号读取路径使用。 |

Dear ImGui 还包含其自身标注来源的字体与 stb 辅助实现；请保留上游源码中的声明。
ShadowHook 构建会在 `cmake-build-debug/licenses/dfm_shadowhook/NOTICES.txt`
生成其依赖的完整 notice，并将相同声明保留在合体动态库中。本项目未随附 Android
系统字体、Android 系统实现或原项目的其他第三方依赖。
构建使用的 Android NDK 工具链按其自身条款提供。

Portions of this software are copyright © 2026 The FreeType Project
(www.freetype.org). All rights reserved.

SF 原生显示查询来自 `dfm-plus-gongyi/user/src/sf_display_info.cpp`；触摸设备发现及
旋转映射参考该工程的 `touch.cpp`。所需实现已纳入当前源码，构建不读取来源工程。

第一方代码的许可证仍待所有者确定，本文件仅记录第三方来源。
旋转 shader 的原始注释指向 `UI/GraphicsOpenGL.cpp`；该外部来源的权属和许可尚未核验。
