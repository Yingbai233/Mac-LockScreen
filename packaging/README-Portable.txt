# Mac-LockScreen

## 使用方式

- 双击 `MacLockScreenConfig.exe` 打开设置，可调整锁屏样式、壁纸、字体、语言等。
- 按 `Win + L` 锁定电脑查看效果；锁屏时按 `Esc` 返回 Windows 原生登录界面。
- 在设置「关于 → 软件服务」中点击「启动服务」或「关闭服务」，启用或停用 Mac-LockScreen 锁屏。
- 外观配置保存在根目录 `config.ini`；玻璃材质参数位于隐藏的 `data\LiquidGlass.ini` 与 `data\PopupGlass.ini`。

## 安装方式

- 免安装：从 GitHub Releases 下载 `Mac-LockScreen-v1.0.0-win-x64.zip`，解压到固定目录。
- 双击 `MacLockScreenConfig.exe`，进入「关于 → 软件服务」，点击「启动服务」并允许管理员权限，即可完成启用，无需运行安装脚本。
- 需要移动目录时，先关闭服务，移动后再启动服务。
- 卸载时先关闭服务，再删除整个文件夹即可。

## 运行方式

- 系统要求：64 位 Windows 10 / 11。
- 设置程序为 `MacLockScreenConfig.exe`；守护服务会按需启动锁屏宿主 `MacLockScreen.exe`。
- 解锁密码由 Windows 原生校验，本软件不保存密码。
- 若需紧急恢复 Windows 原生锁屏，请以管理员身份运行 `scripts\restore-native.bat`。

## 使用项目

- [Microsoft Edge WebView2 SDK](https://learn.microsoft.com/microsoft-edge/webview2/)：WebView2 构建依赖。
- [0kzh/glisse](https://github.com/0kzh/glisse)（MIT）：液态玻璃控件参考与实验性集成。
- [Yingbai233/PhigrOSLock](https://github.com/Yingbai233/PhigrOSLock)（MIT）：凭据提供程序与守护服务基础。
- [zagnut531/macOS-26-Icons](https://github.com/zagnut531/macOS-26-Icons)：设置侧栏图标素材。
