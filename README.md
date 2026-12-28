# VideoCover

VideoCover 是一个 Windows 视频封面生成工具，支持从视频中截取画面、保存自定义封面、批量生成封面，以及通过资源管理器扩展显示自定义缩略图。

## 项目结构

- `VideoCover-Portable/`：主程序、资源管理器缩略图扩展和构建脚本
- `UI/`：界面设计稿与 Logo 资源

## 构建

需要 Windows 10/11 x64、Visual Studio C++ 工具、CMake，以及 FFmpeg 的 `ffmpeg.exe` 和 `ffprobe.exe`。

在 Visual Studio x64 开发命令行中运行：

```bat
cd VideoCover-Portable
build_portable.bat
```

构建和打包产物会生成到 `VideoCover-Portable/dist/`，该目录不会提交到 Git 仓库。
