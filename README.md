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

顶部搜索框可直接搜索 QQ 音乐的歌曲、专辑、歌手和歌单，无需配置本地服务。搜索结果页可切换「全部 / 网易云 / QQ 音乐」。配置网易云 API 后，「全部」会合并两平台的搜索结果并标注来源。QQ 音乐的专辑和歌手可打开详情查看曲目，播放时优先获取 QQ 音乐歌词。

Virela 支持接入以下两个开源 API。可以自行部署，也可以连接已有实例。也可按需配置 LX HTTP API 或本地自定义源脚本。只使用本地曲库时可以跳过本节。

- **主服务** · 提供发现、搜索、曲目详情和播放地址。[api-enhanced 源码与部署说明](https://github.com/NeteaseCloudMusicApiEnhanced/api-enhanced)
- **可选备用服务** · 提供备用播放地址和歌词。[Meting API 源码与部署说明](https://github.com/xizeyoupan/Meting-API)

主服务应提供 `/cloudsearch`、`/playlist/detail` 和 `/song/url/v1` 等接口，备用服务应支持 `type=url` 等查询参数。

### 本机 Node.js

同时部署两个服务时，使用 Node.js 22 或更新版本，并为主服务安装 pnpm。分别从上方链接获取源码，在各自项目目录执行以下 PowerShell 命令。

**主服务（api-enhanced）**

```powershell
pnpm install
$env:HOST = "127.0.0.1"
$env:PORT = "3000"
$env:ENABLE_FLAC = "true"
node app.js
```

**备用服务（Meting API）**

```powershell
npm install
$env:PORT = "3001"
node node.js
```

Linux 和 macOS 的启动命令分别为 `HOST=127.0.0.1 PORT=3000 ENABLE_FLAC=true node app.js` 和 `PORT=3001 node node.js`。主服务可通过 `ENABLE_FLAC` 启用无损音质。

### Docker 或远程服务

两个容器均监听 `3000`，以下命令将它们分别映射到本机端口 `3000` 和 `3001`。

```sh
docker run -d --name virela-catalog -p 127.0.0.1:3000:3000 \
  -e ENABLE_FLAC=true moefurina/ncm-api:latest

docker run -d --name virela-fallback -p 127.0.0.1:3001:3000 \
  intemd/meting-api:latest
```

已有远程部署时，使用本机可访问的 HTTP 或 HTTPS 接口地址。

### 在 Virela 中配置

1. 打开 **设置 → 在线与缓存**，填写主服务地址，例如 `http://127.0.0.1:3000`。如已部署备用服务，按接口实际路径填写地址，例如 `http://127.0.0.1:3001/api`。
2. 点击 **测试连接**，确认服务可用。主服务也可通过 `http://127.0.0.1:3000/search/hot` 自检，兼容接口应返回成功的 JSON 响应。
3. 如需托管本机 Node.js 服务，开启 **随 Virela 自动启动本地后端**，并选择相应的服务目录。Virela 会识别 `server.js`、`server.mjs`、`app.js`、`index.js` 或 `index.mjs`。使用 `node.js` 入口的服务可按上述命令启动。Virela 会直接复用已在运行的服务。

### LX HTTP API 与自定义源脚本

在 **设置 → 在线与缓存 → 第三方解灰 / LX 音源** 中可以同时配置以下两种播放来源。

- 在 **LX HTTP API** 中填写自建或已获得访问权限的服务地址，例如 `http://127.0.0.1:9763`。服务需要支持 `GET /url/{source}/{id}/{quality}`。也可填写以 `/url` 结尾的地址，或使用包含 `{source}`、`{id}`、`{quality}`、`{title}`、`{artist}`、`{album}` 的 URL 模板。若服务要求认证，在 **X-Request-Key（可选）** 中填写密钥。**测试连接**依次检查 `/health` 和服务根路径。
- 使用 **本地 LX 自定义源** 时，先安装 Node.js 18 或更新版本，然后点击 **导入 .js** 并选择 UTF-8 脚本。Virela 保存文件路径并显示脚本名称、状态和支持的来源。修改脚本后点击 **重新加载**，或点击 **清除** 停用。请仅导入可信脚本。脚本可以发起网络请求，并在独立 Node.js 进程内的 JavaScript VM 上下文中运行。[LX Music 自定义源 API v2](https://lxmusic.toside.cn/desktop/custom-source)

同时启用两种来源时，Virela 先尝试已就绪且支持该平台的脚本，再尝试 HTTP 接口。需要优先使用 LX 时，将 **直链播放地址优先级**设置为 **LX / 解灰音源优先**。LX 用于获取播放地址，发现页仍由主服务提供。HTTP 地址、密钥和脚本路径均由用户配置。

## 从源码构建

需要 CMake 3.28 以上、Ninja、Qt 6.9.1（含 Qt Shader Tools）和 FFmpeg 开发库。Windows 使用 MSVC 2022 和 FFmpeg 9.0.2 Shared Dev。

### Windows

配置 `QT6_DIR` 为 Qt SDK 根目录，`FFMPEG_ROOT` 为 FFmpeg Shared Dev 根目录。以下脚本编译、测试并生成 `dist/Virela/` 便携包。

```powershell
.\scripts\build_windows.ps1
```

安装 [Inno Setup 6](https://jrsoftware.org/isdl.php)（6.3 或更新的 6.x 版本）后，在仓库根目录运行以下命令，将已构建的 `dist/Virela/` 打包成 `dist/Virela-x64-setup.exe`。

```powershell
.\scripts\build_installer.ps1
```

安装包支持 Windows 10/11 x64，默认安装到当前用户的 `%LOCALAPPDATA%\Programs\Virela`，无需管理员权限。本机 API 服务目录和自定义音源脚本按需配置。GitHub Release 提供 Windows 安装包、便携 ZIP 和 SHA-256 校验文件。

### Linux 和 macOS

Linux 使用 `linux-release`，macOS 使用 `macos-release`。将命令中的 `<preset>` 和 `<Qt SDK>` 替换为对应预设和 Qt SDK 路径。

```sh
cmake --preset <preset> -DCMAKE_PREFIX_PATH="<Qt SDK>"
cmake --build --preset <preset> --parallel
ctest --preset <preset> --output-on-failure
```

Linux 可执行文件为 `build/linux-release/virela`。macOS 应用为 `build/macos-release/Virela.app`。
