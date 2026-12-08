<h1 align="center"><img src="docs/images/fluentsetup-cover.webp" alt="FluentSetup" width="100%"></h1>

<p align="center"><strong>将 Windows 应用打包成单个 Setup.exe。</strong><br>
用 WinUI 图形界面选择要分发的文件和安装选项，再用同一份配置在 CI 中构建新版本。</p>

<p align="center"><a href="https://github.com/TIANLI0/FluentSetup/releases/latest"><strong>下载 FluentSetup</strong></a> &nbsp;·&nbsp; <a href="#快速开始">快速开始</a> &nbsp;·&nbsp; <a href="docs/project-file.md">配置参考</a> &nbsp;·&nbsp; <a href="README.md">English</a></p>

<p align="center">
  <a href="docs/images/thrm-installer.png"><img src="docs/images/thrm-installer.png" width="760" alt="THRM 3.10.0 重新安装界面，显示已验证的发布者、必需的 PawnIO 驱动和开机自启动选项"></a><br>
  <em>THRM 3.10.0 · Windows 11 上的深色 Mica 重新安装界面</em>
</p>

THRM 将 PawnIO 驱动设为必选组件，电脑上已有符合版本要求的驱动时就会跳过安装。用户可以自行决定是否开机启动，后续升级也会保留这个选择。[查看 THRM 3.10.0 的打包配置](https://github.com/TIANLI0/THRM/blob/v3.10.0/build/windows/installer/fluentsetup.json)

## 快速开始

在 Windows 10（1809 及以上）或 Windows 11 上，下载 `FluentSetup-<版本>-Setup.exe` 即可安装 Builder，并将 `fsetup` 加入 PATH。构建服务器可以直接下载自包含的命令行工具，支持 Windows x64、Linux x64 和 macOS arm64。[前往发布页](https://github.com/TIANLI0/FluentSetup/releases/latest)

### 使用图形界面

打开 Builder，选择「新建项目」，选中应用的构建目录，确认名称和发布者。点击「预览」查看安装窗口，确认后点击「构建安装包」。

<details>
<summary>查看 Builder 中的 Contoso Notes 示例项目</summary>

<a href="docs/images/builder-overview.png"><img src="docs/images/builder-overview.png" width="860" alt="Builder 中的 Contoso Notes 项目总览，显示打包内容、预览和构建入口"></a>

</details>

### 使用 PowerShell

将已构建的应用放在 `publish\` 下，从它的上一级目录执行以下命令，即可创建项目、生成安装包并校验包内文件。

```powershell
fsetup init installer --source .\publish --name "Contoso Notes" --id Contoso.Notes --publisher Contoso --version 1.0.0
fsetup validate installer\fluentsetup.json
fsetup build installer\fluentsetup.json
fsetup inspect "installer\dist\Contoso Notes-1.0.0-Setup.exe" --verify
```

将 `installer/fluentsetup.json` 与应用代码一起提交。要调整分发文件、随包附带运行库或为安装程序签名，都可以修改这份配置。[示例项目](samples/DemoApp/fluentsetup.json) · [配置字段参考](docs/project-file.md)

## 安装器特性

- **原生 Windows 界面。** 在 Windows 11 上，WinUI 3 安装界面的 Mica 材质会融入桌面壁纸的色调。如果目标电脑缺少兼容的 Windows App Runtime，安装程序会自动使用内置的 Win32 界面。安装引擎可以离线运行，应用自身需要的运行库则可选择随包分发或在安装时下载。[前置依赖配置](docs/project-file.md#requirements)
- **打包体积。** 在 2026 年 11 月的 x64 构建中，除了压缩后的应用文件，DemoApp 的安装器占 **975.6 KiB**，THRM 3.8.0 的安装器占 **1,417 KiB**。CI 会检查这部分开销是否超过 5 MiB。[体积明细](docs/size-report.md)
- **升级、修复与卸载。** 安装程序记录每一步变更，安装失败或取消时可据此回滚。用户可以从 Windows 设置中修复安装或更改选项。配置 GitHub Releases 或 JSON 更新源后，还能从应用内发起更新，按需启用差分下载。[修改与修复](docs/project-file.md#changing-and-repairing-an-installation) · [应用内更新](docs/updates.md)
- **桌面与系统集成。** 用项目配置声明快捷方式、文件关联、URL 协议、服务和注册表项。安装包支持按用户或按计算机安装、静默部署和 Authenticode 签名，安装界面内置 11 种语言。[桌面集成](docs/project-file.md#shortcuts) · [签名](docs/project-file.md#signing) · [本地化](docs/project-file.md#localization)

## 接入 GitHub Actions

在工作流检出代码并构建应用后，将项目路径传给 FluentSetup。下一步可以直接用它返回的路径上传安装包。

```yaml
- name: Build Windows installer
  id: setup
  uses: TIANLI0/FluentSetup@v1
  with:
    project: installer/fluentsetup.json

- uses: actions/upload-artifact@v7
  with:
    name: windows-installer
    path: ${{ steps.setup.outputs.setup-path }}
```

如果项目把应用版本写成 `$(Version)`，可以通过 `defines: Version=1.2.3` 传入发布版本。Action 还会输出 `setup-sha256` 和 `app-version`。[Action 参数与输出](action.yml) · [在 Linux 和 macOS 上构建](docs/cross-platform.md)

## 从已有安装器迁移

运行 `fsetup import path/to/setup.iss` 或 `fsetup import path/to/installer.nsi`，可生成项目配置和一份列出待处理项的 `import-report.md`。如果还要为老用户原地升级，需核对旧版卸载项、更新器下载的文件名和启动参数。例如，THRM 保留了 `THRM-amd64-installer.exe` 文件名和 `/S` 静默安装参数，已发布的旧版更新器可以直接调用新安装包。[脚本导入指南](docs/import.md) · [迁移案例](docs/thrm.md)

## 文档导航

| 想做什么 | 对应文档 |
| --- | --- |
| 编写项目、校验配置 | [项目配置与 CLI](docs/project-file.md) · [JSON Schema](shared/schemas/fluentsetup.project.schema.json) · [配置编写指南](docs/ai-guide.md) |
| 发布和批量部署 | [MSBuild、.NET 工具与类库](docs/msbuild.md) · [winget](docs/winget.md) · [Intune 与静默安装](docs/enterprise.md) |
| 排查安装问题 | [Setup.exe 命令行参数](docs/project-file.md#setupexe-command-line) · [日志、恢复与退出码](docs/diagnostics.md) |
| 参与 FluentSetup 开发 | [架构](docs/architecture.md) · [安装包格式](docs/package-format.md) · [界面与工作进程协议](shared/protocols/ui-protocol.md) · [安全设计](docs/security.md) |

<details>
<summary><strong>从源码构建和测试 FluentSetup</strong></summary>

在 Windows 上安装 .NET 10 SDK、Visual Studio 2022 或更高版本，并勾选「使用 C++ 的桌面开发」工作负载。在仓库根目录执行以下命令。

```powershell
.\scripts\build.ps1
.\out\bin\x64\Release\FluentSetup.Tests.Native.exe
dotnet test tests\Builder.Core.Tests -c Release
.\tests\Integration\e2e.ps1
.\tests\UI\ui-tests.ps1
.\scripts\size-report.ps1
```

集成测试和 UI 测试会为当前用户安装并移除示例应用。运行 `.\scripts\package-release.ps1` 可在 `out\release` 中生成发布文件。

</details>

[更新日志](CHANGELOG.md) · [MIT 许可证](LICENSE) · [第三方组件声明](THIRD-PARTY-NOTICES.md)
