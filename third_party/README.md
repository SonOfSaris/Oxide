# Third-party code

| Folder | What | Version | License |
|---|---|---|---|
| [imgui](imgui) | [Dear ImGui](https://github.com/ocornut/imgui) by Omar Cornut: the core, plus the Win32 and Direct3D 11 backends. [gipui](../tools/gipui/README.md) draws its window with it. | 1.93.1 | MIT ([imgui/LICENSE.txt](imgui/LICENSE.txt)) |

The files are copied from the upstream repository; the version is `IMGUI_VERSION` in `imgui/imgui.h`. `tools\build.bat` compiles them once into `build\obj\imgui`; delete that folder after updating them.
