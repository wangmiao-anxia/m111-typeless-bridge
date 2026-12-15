# M111 Typeless Bridge

Windows 蓝牙桥接程序：将科大讯飞 M111 鼠标的语音输入经 VB-CABLE 提供给 Typeless，并可将鼠标语音键映射为 Typeless 的右 Alt 快捷键。

## 工作方式

- 鼠标通过蓝牙连接；无需 USB 接收器。
- 桥接程序调用用户本机的讯飞 Assistant5 设备组件，解码音频并发送到 `CABLE Input`；Typeless 中手动选择 `CABLE Output`。
- `--hardware-toggle` 让鼠标语音键切换底层录音的启动与停止；`--tap-hotkey` 同时模拟右 Alt 的轻按。该模式已在一台设备上成功测试，其他设备及软件版本的兼容性尚未验证。
- 使用前关闭讯飞语音助手，避免设备连接冲突。程序启动时会短暂请求录音然后请求停止；蓝牙自动重连尚未验证。

## 构建和运行

1. 安装 Windows x64、Visual C++ 构建工具、Typeless 和 VB-CABLE。保持 Windows 默认音频设备按个人需要设置。
2. 从自己安装的讯飞 Assistant5 中，将 `native/windows` 目录复制到本项目的 `native/windows`。本仓库不包含讯飞组件、驱动或 VB-CABLE；使用这些组件须遵守各自的授权条款。
3. 在 Visual Studio 开发者命令提示符中进入仓库目录，运行 `build.cmd`。
4. 通过蓝牙连接 M111，退出讯飞语音助手。运行：

   ```cmd
   build\m111_bridge.exe --sdk-dir native --device "CABLE Input" --hardware-toggle --tap-hotkey
   ```

   程序会尝试发现设备地址。若发现失败，可附加 `--device-address 你的蓝牙地址`。等待 `hardware_toggle_ready`。
5. 在 Typeless 选择 `CABLE Output`。按一下鼠标语音键开始说话，再按一下结束。按 Ctrl+C 停止桥接。

若快捷键模拟不兼容，可以改用 `--hardware-toggle --no-hotkey`，鼠标键控制收音，并手动使用 Typeless 快捷键。

代码依赖讯飞组件的非公开接口及特定版本的函数布局，升级后可能失效。日志和录音可能包含敏感信息，不应提交到仓库。

