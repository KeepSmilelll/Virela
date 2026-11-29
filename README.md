# Virela

Virela 是一款面向 Windows、Linux 和 macOS 的桌面音乐播放器，支持在线流媒体和本地曲库，使用 Qt Quick、C++20 和 FFmpeg 构建。

## 下载

从 [GitHub Releases](https://github.com/KeepSmilelll/Virela/releases/latest) 下载 Windows x64 便携包，解压后运行 `Virela.exe`。Linux 和 macOS 可按下方说明从源码构建。

## 功能

- **在线音乐**　搜索、推荐歌单、歌词和封面，支持按需选择曲目下载并加入曲库。
- **本地曲库**　按专辑、歌手或文件夹浏览，支持 CUE 分轨、M3U 导入导出、收藏和播放历史。
- **音频播放**　支持 FLAC、ALAC、WAV、DSD 等格式，提供无缝播放、均衡器和 ReplayGain。Windows 支持 WASAPI 独占输出。
- **播放界面**　逐字歌词、迷你播放器、沉浸模式和系统媒体控制。

## 在线音源部署

Virela 的在线功能可接入兼容的开源 API 服务。你可以自行部署，也可以连接已有实例。主服务提供发现、搜索和曲目详情，可选的备用服务提供播放直链和歌词。只使用本地曲库时可以跳过本节。

主服务应提供 `/cloudsearch`、`/playlist/detail` 和 `/song/url/v1` 等接口，备用服务应支持 `type=url` 等查询参数。

### 本机 Node.js

安装 Node.js 18 或更新版本，获取兼容服务的源码并进入其目录。安装依赖后，按服务的入口文件启动。以下以 PowerShell 和 `app.js` 为例。

```powershell
npm install --omit=dev
$env:HOST = "127.0.0.1"
$env:PORT = "3000"
$env:ENABLE_FLAC = "true"
node app.js
```

Linux 和 macOS 可使用 `HOST=127.0.0.1 PORT=3000 ENABLE_FLAC=true node app.js`。服务支持 `ENABLE_FLAC` 时可用它开启无损音质。部署备用服务时，在它自己的目录安装依赖，将端口改为 `3001`，并执行该服务的入口文件。

### Docker 或远程服务

将下列示例镜像替换为兼容服务实际提供的镜像。示例假定容器内服务监听 `3000`。备用服务使用独立的镜像与宿主机端口 `3001`。

```sh
docker run -d --name virela-catalog -p 127.0.0.1:3000:3000 \
  -e ENABLE_FLAC=true registry.example/catalog-api:latest

docker run -d --name virela-fallback -p 127.0.0.1:3001:3000 \
  registry.example/stream-api:latest
```

已有远程部署时，使用本机可访问的 HTTP 或 HTTPS 接口地址。

### 在 Virela 中配置

1. 打开 **设置 → 在线与缓存**，填写主服务地址，例如 `http://127.0.0.1:3000`。如已部署备用服务，按接口实际路径填写地址，例如 `http://127.0.0.1:3001/api`。
2. 点击 **测试连接**，确认服务可用。主服务也可通过 `http://127.0.0.1:3000/search/hot` 自检，兼容接口应返回成功的 JSON 响应。
3. 如需托管本机 Node.js 服务，开启 **随 Virela 自动启动本地后端**，并选择相应的服务目录。Virela 会识别 `server.js`、`server.mjs`、`app.js`、`index.js` 或 `index.mjs`。已在运行的服务会直接复用。

## 从源码构建

需要 CMake 3.28 以上、Ninja、Qt 6.9.1（含 Qt Shader Tools）和 FFmpeg 开发库。Windows 使用 MSVC 2022 和 FFmpeg 9.0.2 Shared Dev。

### Windows

配置 `QT6_DIR` 为 Qt SDK 根目录，`FFMPEG_ROOT` 为 FFmpeg Shared Dev 根目录。以下脚本编译、测试并生成 `dist/Virela/` 便携包。

```powershell
.\scripts\build_windows.ps1
```

### Linux 和 macOS

Linux 使用 `linux-release`，macOS 使用 `macos-release`。将命令中的 `<preset>` 和 `<Qt SDK>` 替换为对应预设和 Qt SDK 路径。

```sh
cmake --preset <preset> -DCMAKE_PREFIX_PATH="<Qt SDK>"
cmake --build --preset <preset> --parallel
ctest --preset <preset> --output-on-failure
```

Linux 可执行文件为 `build/linux-release/virela`。macOS 应用为 `build/macos-release/Virela.app`。
