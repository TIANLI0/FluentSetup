<h1 align="center"><img src="docs/images/fluentsetup-cover.webp" alt="FluentSetup" width="100%"></h1>

<p align="center"><strong>Package your Windows app as a single Setup.exe.</strong><br>
Choose files and install options in the WinUI Builder. Use the same project to ship upgrades from CI.</p>

<p align="center"><a href="https://github.com/TIANLI0/FluentSetup/releases/latest"><strong>Download</strong></a> &nbsp;·&nbsp; <a href="#quick-start">Quick start</a> &nbsp;·&nbsp; <a href="docs/project-file.md">Project reference</a> &nbsp;·&nbsp; <a href="README.zh-CN.md">简体中文</a></p>

<p align="center">
  <a href="docs/images/thrm-installer.png"><img src="docs/images/thrm-installer.png" width="760" alt="THRM 3.10.0 reinstall screen showing the verified publisher, required PawnIO driver and startup option"></a><br>
  <em>THRM 3.10.0 · Reinstalling with the dark Mica theme on Windows 11</em>
</p>

THRM marks its PawnIO driver as required and skips driver installation when a suitable version is already present. Users choose whether THRM starts with Windows, and upgrades preserve that choice. [THRM 3.10.0 project file](https://github.com/TIANLI0/THRM/blob/v3.10.0/build/windows/installer/fluentsetup.json)

## Quick start

On Windows 10 (1809+) or Windows 11, choose `FluentSetup-<version>-Setup.exe` to install the Builder and add `fsetup` to your PATH. For a build server, use the self-contained CLI archive for Windows x64, Linux x64 or macOS arm64. [Release downloads](https://github.com/TIANLI0/FluentSetup/releases/latest)

### With the Builder

Select **New project**, choose your app’s build folder, and confirm the name and publisher. Select **Preview** to try the installer, then **Build installer** to generate the executable.

<details>
<summary>View the Contoso Notes sample in FluentSetup Builder</summary>

<a href="docs/images/builder-overview.png"><img src="docs/images/builder-overview.png" width="860" alt="Builder overview for Contoso Notes, showing the package contents, Preview and Build installer"></a>

</details>

### With PowerShell

Place your built app in `publish\`. Run these commands from its parent folder to create and verify your first installer.

```powershell
fsetup init installer --source .\publish --name "Contoso Notes" --id Contoso.Notes --publisher Contoso --version 1.0.0
fsetup validate installer\fluentsetup.json
fsetup build installer\fluentsetup.json
fsetup inspect "installer\dist\Contoso Notes-1.0.0-Setup.exe" --verify
```

Commit `installer/fluentsetup.json` alongside your app. Edit this file to choose which files to ship, bundle a runtime, or sign the installer. [Example project](samples/DemoApp/fluentsetup.json) · [Project file reference](docs/project-file.md)

## Installer features

- **A native Windows installer.** On Windows 11, the WinUI 3 installer uses Mica to pick up color from the desktop wallpaper. Setup uses its built-in Win32 interface when a compatible Windows App Runtime is unavailable. The installer engine runs offline. You choose which prerequisites your app bundles or downloads. [Prerequisite options](docs/project-file.md#requirements)
- **Package size.** In the November 2026 x64 builds, the installer added **975.6 KiB** to DemoApp and **1,417 KiB** to THRM 3.8.0, on top of each app’s compressed files. CI checks this overhead against a 5 MiB budget. [Size breakdown](docs/size-report.md)
- **Upgrade, repair and uninstall.** Setup journals changes so it can roll them back after failure or cancellation. Users can repair an installation or change options from Windows Settings. Configure a GitHub release or JSON feed to enable in-app updates and optional differential downloads. [Repair](docs/project-file.md#changing-and-repairing-an-installation) · [Updates](docs/updates.md)
- **Windows integration.** Declare shortcuts, file associations, URL schemes, services and registry values in the project. Packages support per-user and per-machine installation, silent deployment and Authenticode signing. The installer includes 11 languages. [Desktop integration](docs/project-file.md#shortcuts) · [Signing](docs/project-file.md#signing) · [Localization](docs/project-file.md#localization)

## Build in GitHub Actions

After checkout and your app’s build step, pass the project to the action. Its output points to the installer you can upload as a release asset.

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

Projects that use `$(Version)` in the app version can pass `defines: Version=1.2.3`. The action also returns `setup-sha256` and `app-version`. [Action inputs and outputs](action.yml) · [Building on Linux and macOS](docs/cross-platform.md)

## Migrating an existing installer

Run `fsetup import path/to/setup.iss` or `fsetup import path/to/installer.nsi` to generate a project and an `import-report.md` checklist. To upgrade existing users in place, match the old uninstall entry, release filename and updater switches. For example, THRM kept the filename `THRM-amd64-installer.exe` and the `/S` switch so its existing updater could run the new installer. [Import guide](docs/import.md) · [Migration case studies](docs/thrm.md)

## Documentation

| Task | Reference |
| --- | --- |
| Author a package or validate it in tooling | [Project settings and CLI](docs/project-file.md) · [JSON Schema](shared/schemas/fluentsetup.project.schema.json) · [Authoring guide](docs/ai-guide.md) |
| Publish and deploy | [MSBuild, .NET tool and library](docs/msbuild.md) · [winget](docs/winget.md) · [Intune and silent installation](docs/enterprise.md) |
| Troubleshoot a deployment | [Setup.exe switches](docs/project-file.md#setupexe-command-line) · [Logs, recovery and exit codes](docs/diagnostics.md) |
| Work on FluentSetup | [Architecture](docs/architecture.md) · [Package format](docs/package-format.md) · [UI/worker protocol](shared/protocols/ui-protocol.md) · [Security](docs/security.md) |

<details>
<summary><strong>Build and test FluentSetup from source</strong></summary>

On Windows, install the .NET 10 SDK and Visual Studio 2022 or newer with the **Desktop development with C++** workload. The WinUI front end (`src/Setup.WinUI`) also needs the **C++ Universal Windows Platform tools** component (without it the build stops with MSB8036); `.\scripts\build.ps1 -Skip WinUI` builds everything else. Run these commands from the repository root.

```powershell
.\scripts\build.ps1
.\out\bin\x64\Release\FluentSetup.Tests.Native.exe
dotnet test tests\Builder.Core.Tests -c Release
.\tests\Integration\e2e.ps1
.\tests\UI\ui-tests.ps1
.\scripts\size-report.ps1
```

The integration and UI suites install and remove the sample app for the current user. Run `.\scripts\package-release.ps1` to produce release files in `out\release`.

</details>

[Changelog](CHANGELOG.md) · [MIT license](LICENSE) · [Third-party notices](THIRD-PARTY-NOTICES.md)
