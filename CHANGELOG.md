# Changelog

All notable changes to FluentSetup are listed here. Versions follow [Semantic Versioning](https://semver.org/); the
release workflow publishes the section of the pushed tag as the release notes.

## [Unreleased]

### Added

- Language picker. On the first page of an install, a project can offer its installer languages in a drop-down; the
  installer switches at once and the choice is kept in the install record and in Settings > Apps, so uninstall,
  modify and repair open in the language of the install (`/lang` still wins). New project properties `ui.languages`
  (the languages on offer, built-in or with package strings) and `ui.languagePicker` (`false` hides the picker); with
  `ui.languages` set, `ui.defaultLanguage` and the Windows display languages pick only from the list. The Builder has
  fields for both, and checks them (FS1316 unknown language, FS1317 listed twice, FS1318 `defaultLanguage` not in the
  list). A package can name its own languages with `language.name` in `ui.strings`. The picker is as wide as the
  longest language name, its label is the string `label.language` (translated, and overridable in `ui.strings`), and
  switching the language changes the texts of the existing controls instead of building the page again: nothing
  blinks, and the values, focus and selection stay.
- `ui.licenseStyle: "step"`: the license is the second step of a first install (after the settings page, if any). The
  first page offers **Next** and has no "By installing" sentence; the step shows the license, or the license list,
  with **Back** at the left and **Install** and **Cancel** at the right, and no accept box: Install accepts the
  license. On a list row's text, **Back to list** is the only button (Esc does the same); on the step itself Esc is
  Cancel. The Builder offers it in the license style box. Quiet installs are unchanged.
- License list. With `ui.licenseStyle: "inline"` or `"step"`, the new project property `ui.licenseList` makes the
  license link (or the step) show components in groups (name and role, credit, short license name) like the Licenses page of an app; a click on
  a row, or Enter, shows that component's license text inside the installer, and **Back to list** (new string
  `license.backToList`) or Esc returns. Rows come from files, with texts per language, and an optional note under the
  list; `ui.license` / `ui.licenses` stay the accepted text for quiet installs and winget. Both interfaces show it. New
  diagnostics FS1319 (list with the page style), FS1329–FS1335 (empty groups, missing name or license, no files,
  file not found or too large, list too large, a text key that is not a language tag).

### Changed

- `ui.licenseStyle: "inline"`: the license opened from the first-page link is only for reading. Its one button is
  **Back to setup** (new string `license.backToSetup`; Esc does the same), an ordinary button at the left of the
  bottom bar; Install, Cancel and "launch when ready" are not shown there, so the button cannot be taken for leaving
  the installer. The sentence with the link on the first page uses the body text of the page instead of the smaller
  grey caption.
- A back button is at the left edge of the bottom bar on every page, in every license style (Settings **Back**, the
  license page's **Back**, **Back to setup**, **Back to list**), in both interfaces. Buttons that are not a way back,
  such as **Repair** when changing an installed app, stay at the right.
- "Launch when ready" is shown on the first page only, where it no longer shares the left of the bottom bar with a back
  button. Its choice is kept and used by the install.

## [1.6.1] - 2026-12-01

### Fixed

- Installing one variant now also removes files of the other variants that no install record lists, e.g. the .NET
  runtime of a self-contained build installed by an adopted Inno Setup install. Before, updating such an install to
  the framework-dependent variant left `hostfxr.dll` / `coreclr.dll` next to the app, which then started app-local and
  failed with "You must install or update .NET" (0x80008096). Unknown files and `preserve` files are not touched.

## [1.6.0] - 2026-11-23

### Security

- Setup.exe, the elevated worker, the relocated uninstaller and the WinUI front end no longer load `version.dll`,
  `RstrtMgr.dll` or `propsys.dll` from their own folder (Downloads, `%TEMP%`): they are delay-loaded after the
  system32-only DLL search is set, and every program is linked with `/DEPENDENTLOADFLAG:0x800`. CI checks that the
  shipped programs import nothing else statically (`scripts/check-imports.ps1`).
- Repair runs the original Setup.exe only when the whole file matches the SHA-256 recorded at install time, is signed
  by `update.signer` (and by the installed uninstaller's signer when that one is signed), and, when elevated, only
  from a copy in an administrators-only folder. Installs recorded by 1.5.0 or older repair from the update source
  instead. Elevated `/install-update` runs the downloaded setup from such a copy too.
- Data folders removed with administrator rights are deleted through handles and never through a junction or
  symbolic link swapped in during the removal.
- Prerequisite installers stay locked from verification until they have started, and elevated setups keep them in an
  administrators-only folder.
- A per-machine install takes ownership of an empty install folder chosen by the user before writing to it, and
  refuses a non-empty existing folder that standard users can change (`path.insecure`).
- The elevated worker writes its log through a handle from the setup that started it instead of a path given on the
  command line.
- `update.signer` and prerequisite `signer` are compared with the certificate's subject common name only.
- JSON numbers that are not integers or out of range are rejected instead of truncated.

### Added

- `install.legacyMsi` (`productCodes`, `upgradeCodes`): setup removes an earlier version installed by an MSI (WiX
  and others) before writing files, per user or per machine, and reports a needed restart with exit code 3010. New
  checks FS1684, FS1685. The project file reference has sections on moving from WiX / an MSI and from Squirrel or
  Velopack.
- Update channels: `update.channel` (default `stable`), a `channels` object in the update feed next to the stable
  fields older versions read, `/channel` for Setup.exe, `/check-update` and `/install-update` (Setup.exe and
  `/install-update` remember it for later updates), and `fsetup build --feed latest.json --feed-channel beta`, which updates only that channel of an existing
  feed. FS1711.
- `signing.files` reuses signed copies of unchanged files (`%LocalAppData%\FluentSetup\cache`, `--no-cache` signs
  again), so a timestamp no longer changes them on every build: rebuilds, differential updates and upgrades treat
  them as unchanged.
- New guides: `docs/enterprise.md` (Intune, Configuration Manager, Group Policy) and `docs/updates.md` (checking for
  and installing updates from the app).
- Builder app: `files.variantSelection`, `output.codeFilter`, `signing.trustedSigning.excludeCredentials`, any
  `ui.defaultLanguage`, MSI migration and the update channel can be edited; the Problems list is translated.

### Changed

- The JSON schema accepts what the builder writes (`null` for unset objects, `""` for unset strings) and `$(Name)`
  placeholders wherever a value is checked against a pattern; `fsetup init` output validates without errors.
- File collection diagnostics have their own codes: FS1111 → FS1120, FS1112 → FS1121, FS1113 → FS1122,
  FS1114 → FS1123, FS1115 → FS1124 (FS1111–FS1119 stay the variant checks).
- Builder app: Save As to another folder rewrites the project's relative paths; New, Open and recent projects are
  unavailable during a build and closing the window asks to cancel the build and lets it clean up; text that cannot
  be read back (installer strings, multi-language texts, exit codes) is reported as an error (FS0901–FS0904) instead
  of being dropped on save; validation runs in the background.

### Fixed

- `--arch` (and the architecture MSBuild passes from the runtime identifier) now also applies to `{Architecture}` in
  `output.fileName` and the update asset name: x64 and Arm64 builds of one project no longer overwrite each other.
- With variants, a Setup.exe built earlier into a variant's folder is no longer packed, and FS1110 (main program
  missing) is checked for every variant.
- `fsetup build --feed-url` / `--feed-notes` are checked before the build instead of after writing Setup.exe;
  `--define=Name=Value` is accepted.
- FluentSetup.MSBuild: a `FluentSetupDefines` value ending in `\` no longer swallows the next argument.
- Documentation: `files.variantSelection` is documented in the project file reference; leftovers of the `fluentsetup`
  command name and broken links are fixed.

## [1.5.0] - 2026-11-19

### Added

- `files.variantSelection: "auto"`: setup chooses the variant from the PC. A variant other than the default is
  pre-selected when every requirement limited to it (`requirements.*.variants`) is already on the PC, otherwise the
  default; only variants the PC can run are offered, so the user sees a choice only when there is one. One package can
  install a framework-dependent build where .NET and the Windows App Runtime are present and the self-contained build
  elsewhere, without installing a runtime. Updates keep a variant the user picked while the PC can still run it and
  choose again otherwise; a repair keeps the installed variant; `/variant` still overrides it. New checks: FS1117 (value
  other than `user`/`auto`), FS1118 (fewer than two variants), FS1119 (a non-default variant with no requirement
  limited to it would always be chosen).
- Differential updates, opt-in (`update.differential: true`): the built-in updater keeps the downloaded Setup.exe on
  the user's PC (per user, the last one only) and rebuilds the next one from it, copying the streams it already has and
  fetching only the rest with HTTP range requests. The rebuilt file must match the published SHA-256 and signer like
  any download; without range support, or with little in common, the whole file is downloaded. The kept Setup.exe is
  also the repair source. Off by default: nothing is stored on the user's PC.
- `signing.files`: the app's own programs and DLLs are signed too (copies in the package, one signtool call for many
  files; already signed files are skipped). New checks FS1520, FS2005, FS2006.
- Branch filter for machine code (`output.codeFilter`, on by default): x86/x64 and Arm64 programs and DLLs are
  filtered before compression (relative call targets made absolute) and restored by setup. Native code comes out
  about 4–8 % smaller (MSVC's compiler binaries: 31.3 → 28.9 MB), .NET assemblies about 1 %, at the same build time.
- `fsetup inspect new.exe --diff old.exe`: files added, changed and removed between two packages, and about how much a
  differential update downloads.
- `fsetup build --feed latest.json --feed-url https://…/{FileName}`: writes the update feed (version, url, SHA-256,
  size) for `update.feed` together with the package.
- The Builder app has the new settings: the app's programs to sign (Build › Signing) and differential updates (Upgrade).
- Builds reuse the compressed streams of earlier builds whose files are unchanged
  (`%LocalAppData%\FluentSetup\cache\streams`), the WinUI front end included; `fsetup build --no-cache` compresses
  everything again. Packages are byte-identical either way.

### Changed

- Updates leave files that did not change alone: a file the installed version recorded with the same size and SHA-256,
  and that is still so on disk, is neither backed up nor written again, and a stream with nothing to write is not
  decoded at all. Patch releases install much faster and no longer ask for a restart because of an unchanged file in
  use.
- Setup decodes the payload on up to four threads when it has several streams to write.
- Block ends depend on the files: past 16 MiB a block ends after a file whose path hashes to a boundary, at 32 MiB in
  any case, so a changed file no longer shifts every later block (stream cache, differential updates).
- `output.compression: "normal"` uses long-distance matching over each 32 MiB block (`windowLog` 25): smaller packages
  at about the same build time.
- The command is now `fsetup` (`fsetup.exe`, `fsetup.dll`). `fluentsetup` keeps working as another name: FluentSetup's
  installer puts both on `PATH`, the Linux and macOS archives carry a `fluentsetup` link and the GitHub Action adds
  the alias on every system. The Windows zip holds only `fsetup.exe` (a second copy of the single-file program would
  double the download), and the .NET tool `FluentSetup.Cli` gives only `fsetup` (a .NET tool has one command name).
  The CLI inside FluentSetup.MSBuild is now `tools\cli\fsetup.dll` (the default of `FluentSetupCliPath`).
- `build`, `validate` and `locale add` take the project as optional: a folder means its `fluentsetup.json`, and
  without one they use `fluentsetup.json` in the current folder (`fsetup build -D Version=1.2.3`).

## [1.4.1] - 2026-11-18

### Changed

- The installer's links are icon buttons in the WinUI style (a globe for the website, GitHub's logo for GitHub
  addresses, a page for the release notes, a question mark for help) that wrap into rows, instead of one line of
  underlined text. A website on a known site is named after it ("GitHub" rather than "Website").

### Fixed

- Uninstalling a per-machine app from Settings > Apps failed after the UAC prompt with "The elevated worker did not
  connect" (14): the relocated uninstaller passed `--wait-pid 0` to the elevated worker, which rejected it with an
  invisible message box (only its sound was heard) while the page kept showing "Waiting for administrator
  permission" for a minute. The elevated worker never shows a message box now, and the page leaves that text as soon
  as the worker has connected (the per-user administrator cleanup used to keep it until the end).

## [1.4.0] - 2026-11-17

### Added

- Release binaries are Authenticode-signed (Certum certificate, RFC 3161 timestamp): the WinUI front end
  `FluentSetup.UI.exe` that every setup extracts, the CLI `fluentsetup.exe` of the Windows zip, the Builder app,
  `FluentSetup-1.4.0-Setup.exe` and the `uninstall.exe` it installs.
- Links in the installer: `app.supportUrl`, `app.releaseNotesUrl` and up to 4 `app.links` (e.g. the GitHub
  repository; without a label the site's name is shown) appear with `app.website` in one line on the first page and
  after a successful install ("Website · GitHub · Release notes · Help and support"), in both front ends and all
  11 languages. Links open in the user's browser, never with administrator rights; only http(s) addresses are
  accepted. The support and release-notes links also go to Settings > Apps (`HelpLink`, `URLUpdateInfo`) and to the
  winget manifests (`PublisherSupportUrl`, `ReleaseNotesUrl`); the Inno Setup and NSIS import maps
  `AppSupportURL`/`AppUpdatesURL` and `HelpLink`/`URLUpdateInfo` to them.
- `ui.licenseStyle: "inline"`: one step less. The first page says "By installing, you accept the license terms" with
  a link to read them, and Install starts right away; `"page"` (the default) keeps the license page with its accept box.
- `fluentsetup init` needs only `--source`: like the Builder's New project it picks the main program (skipping
  uninstallers, setups and crash helpers), takes name, publisher and version from its version resource, sets
  `output.directory` and prints the next commands. `validate` prints the Setup.exe path a build would write.
- The GitHub Action builds a project when given `project` (with `defines` and `args`) and returns `setup-path`,
  `setup-sha256` and `app-version`.
- Builder: Build button with F5 on every page, **Run setup** and **Inspect** after a build, the new link fields and
  license style, live errors for the description, output folder and signing fields.

### Changed

- Programs that use the app's files are found by their process (executable inside the installation) plus a bounded
  selection of files, instead of handing every file to Windows Restart Manager. With thousands of files that other
  programs had loaded, the check before an update or uninstall (and the first page of an update) could take minutes.
- Faster installs, updates and uninstalls of apps with many files. The time went to the file system's per-file cost
  (creating, renaming, deleting; most of it real-time virus scanning), not to decompression, so setup now does that
  work in bulk from several threads and journals each step before it happens, as before: folders are created once
  each, files are created just ahead of the decoder, replaced files are moved to the backup together, and the backup or
  trash folder is deleted in parallel. Updates and uninstalls move a folder that holds nothing but the app's own files
  with a single rename instead of one per file (folders with user files, preserved files or links are still handled
  file by file). A failure or cancel still rolls back to exactly the previous state.
- Builds compress the WinUI front end alongside the payload instead of afterwards, hash the finished `Setup.exe` before
  it gets its `.exe` name (real-time scanners read a new executable when it is opened) and compress the header at
  level 12 (19 with `"compression": "max"`): most of a large header is file hashes that do not compress. `-v` logs how
  long writing and verifying took.

## [1.3.0] - 2026-11-14

### Added

- Apps & features **Modify** ("Change <App>" page) checks the package's update source and, when a newer version is
  published, shows "A newer version (x) is available" with an **Update** button (runs
  `uninstall.exe /install-update /passive`). Both front ends, all 11 languages.

### Changed

- An unsigned (or untrusted) setup no longer shows "Unknown publisher" on the first page; a verified signature still
  shows "Verified publisher: <name>". Windows already warns about unsigned files in SmartScreen and UAC.

## [1.2.1] - 2026-11-14

### Fixed

- Texts and licenses a package provides per language fall back to the same language in another region before English
  (Traditional Chinese uses `zh-TW`/`zh-HK`, then `zh-CN`; `de-AT` uses `de-DE`). With the Traditional Chinese
  installer table added in 1.2.0, packages with only `zh-CN` labels showed English to Traditional Chinese users.
- Uninstall removes the `HKCU\Software\Classes\AppUserModelId\<id>` key an unpackaged app registers for the
  AppUserModelIDs the package declares.
- `uninstall.removeRegistryKeys` logs the keys it removed (it removed them but reported a failure).
- `fluentsetup <command> --help` prints the usage instead of an error.

### Added

- `uses: TIANLI0/FluentSetup@latest` follows the newest release (the release workflow moves the `latest` tag along
  with `v1`).
- `FLUENTSETUP_CACHE` moves the cache of bundled Microsoft installers, for isolated builds.
- Releases push the NuGet packages with nuget.org Trusted Publishing (no stored API key); a manual `nuget-only` run
  pushes the packages of an existing release.

## [1.2.0] - 2026-11-14

### Added

- Desktop integration, all declarative and removed on uninstall: `associations` (file types with icon, open command,
  "Open with" and Default apps entry), `protocols` (URL schemes), `shortcuts` (more shortcuts: other programs,
  arguments, desktop or Startup folder, per-shortcut AppUserModelID), `app.appUserModelId`/`toastActivatorClsid` on
  the app's own shortcuts, `registry` values below `Software\<Vendor>`, `environment` variables, `install.appPaths`,
  Windows `services` and `firewall` rules (per-machine installs). Registry changes are journaled and rolled back with
  the files; updates remove what a version no longer declares.
- `inputs`: a Settings page in both interfaces (text, password, choice; required and pattern checks; remembered for
  updates) and `/input id=value`, used as `{Input:id}` in registry values, environment variables, arguments and
  `configFiles` (JSON or INI files updated in place). Placeholders `{InstallDir}`, `{MainExecutable}`, `{AppVersion}`,
  `{AppId}`.
- Modify and Repair: Apps & features "Modify" runs `uninstall.exe /modify` (shortcuts, options and inputs can be
  changed later; the steps of options that were turned on run) and offers Repair (installed files checked against the
  install record; a damaged installation is reinstalled from the original Setup.exe or the update source).
  `/modify` and `/repair` work silently too.
- Prerequisites: `requirements.vcRedist` (Visual C++ 2015-2022 v14) and `requirements.custom` (detected by registry
  value or file). `"auto": "bundle"` stores Microsoft's official installer in Setup.exe at build time (downloaded once a
  day, signature checked, never installed into the app folder); `"auto": "download"` lets setup download it and accept
  it by its Microsoft signature. `download.signer` pins any vendor download to its publisher.
- Restart Manager (`install.restartManager`): programs that hold the app's files are closed before an update or
  uninstall and restarted afterwards; the first page lists them. `install.lockedFiles: "reboot"` replaces files that
  are still in use at the next restart (per-machine; exit code 3010).
- Signing: `signing.signUninstaller` (on by default) — the uninstall.exe setup writes carries the package's signature.
  Signing providers: signtool with a certificate, Azure Trusted Signing, or any signing command (also on Linux and
  macOS). The first page shows "Verified publisher: <name>" or "Unknown publisher".
- `ui.banner`: an image at the top of the first page in both interfaces.
- Installer languages: Traditional Chinese, German, French, Spanish, Portuguese (Brazil), Russian and Italian, in
  addition to English, Simplified Chinese, Japanese and Korean.
- CLI: `fluentsetup import <setup.iss|script.nsi>` turns an Inno Setup or NSIS script into a project plus a migration
  report; `fluentsetup winget` writes winget manifests for a built Setup.exe; `fluentsetup versions
  <webview2|windowsappruntime|dotnet|vcredist>` lists current versions from Microsoft; `build --refresh-installers`.
- NuGet packages: `FluentSetup.Builder.Core` (library), `FluentSetup.Cli` (.NET tool) and `FluentSetup.MSBuild`
  (`dotnet publish` produces Setup.exe). The CLI also builds installers on Linux and macOS
  (`fluentsetup-<version>-linux-x64.tar.gz`).
- Builder: pages for every new setting, version pickers filled from Microsoft (WebView2, Windows App SDK, .NET, VC++),
  and a preview with the banner, publisher line and Settings page.
- Release assets carry the ARM64 installer runtime too (`output.architecture: "arm64"` / `--arch arm64` now work with
  the released CLI and the GitHub Action). CI builds ARM64 on every push and runs the native tests and the
  end-to-end installs on an ARM64 runner.

### Changed

- A rollback that cannot undo every step keeps only the remaining steps in its journal, so the next run never undoes a
  step twice (which could delete a file the first rollback had restored); transient file locks are retried.
- Revoked or explicitly distrusted signatures are refused (security gap G5). Processes an action leaves running end
  with it (G8). Duplicate JSON keys are refused (G14). The single-instance lock fails closed (G7). Test hooks only work
  in packages built for FluentSetup's own tests (G11). The PFX password no longer appears on signtool's command line (G9).
- The Windows App SDK version accepts 10.x and later. UI tests must pass in CI.
- An elevated Setup.exe with UAC turned off (or as the built-in Administrator) now starts the app after installing
  even when no desktop shell is running, for example on a build server; with UAC on it still never starts it elevated.

## [1.1.0] - 2026-11-13

### Added

- Built-in updates for packaged apps. A project `update` section names the source (`github` releases, or a JSON
  `feed`); the installed `uninstall.exe` then understands `/check-update` (exit code 18 = a newer version is
  published, one JSON line on stdout) and `/install-update` (a small window: check, ask, download with progress;
  `/passive` and `/quiet` ask nothing). The download must come over https, match the published SHA-256 (GitHub's asset
  digest and/or a checksums file such as `SHA256SUMS.txt`, or the feed's), be a FluentSetup package of the same app
  id and architecture with exactly the advertised, newer version, and carry the signature `update.signer` pins. The
  new Setup.exe then runs with `/passive` or `/quiet` and updates like any other upgrade (journaled, rolled back on
  failure, closes and with `/relaunch` restarts the app).
- Exit codes 18 (`UpdateAvailable`) and 19 (`UpdateFailed`); validation codes FS1701–FS1710.
- Builder: "Built-in updates" on the Upgrades page.
- FluentSetup's own installation has an update source, so its `uninstall.exe /install-update` works too.

### Changed

- Builder: the overview shows the publisher and version with `$(Name)` variables replaced.

## [1.0.1] - 2026-11-13

### Fixed

- GitHub Action: on PowerShell 7 the download of `SHA256SUMS.txt` was read as bytes, so `uses: TIANLI0/FluentSetup@v1.0.0`
  stopped with "SHA256SUMS.txt has no entry". CI now runs the action against the latest release.

## [1.0.0] - 2026-11-13

First public release.

### Installer runtime (`Setup.exe`)

- Native C++20 bootstrapper with a statically linked VC runtime and a built-in zstd decoder: no .NET, VC++
  redistributable, WebView2 or network access needed at install time. Under 1 MiB of overhead for a typical app.
- WinUI 3 front end in the style of the Windows App Installer, with a Win32 fallback that has the same layout and
  takes over without restarting anything. English, Simplified Chinese, Japanese and Korean built in; any other language
  from the package. Light, dark and high-contrast themes, per-monitor DPI, UI Automation.
- Per-user or per-machine installs, upgrade, reinstall, downgrade protection, Apps & features registration, shortcuts,
  a self-removing `uninstall.exe`. A write-ahead journal and backups give byte-for-byte rollback on failure or cancel.
- Per-file SHA-256 and Authenticode checks; per-machine work only in a separately elevated worker that installs its
  own embedded package; unsafe install paths refused.
- Prerequisites with version checks (.NET Framework, .NET runtimes, WebView2, Windows App Runtime), installed from a
  bundled installer or a verified https download.
- Declarative extensions: close running processes (or ask the app to exit), options and required components,
  actions from the app's own files with fallbacks, NGen, PATH, uninstall cleanup (scheduled tasks, Run values,
  shortcuts, data, registry keys, changes the app made with administrator rights), user data the user decides about.
- Variants: one package can carry a self-contained and a framework-dependent build; shared files are stored once.

### Replacing Inno Setup and NSIS installers

- Adopts an existing installation by its uninstall key (`adoptExistingInstall`, `legacyUninstallKeys`) and keeps its
  folder; upgrades pre-fill the choices an Inno Setup install recorded.
- Understands the command lines in-app updaters already use: Inno Setup `/SILENT` (progress window only, closes after
  success), `/VERYSILENT`, `/DIR=`, `/LOG=`, `/TASKS=`, `/RELAUNCH=1`, and NSIS `/S`, `/D=`, `/UPDATE`.
- A quiet per-machine update started without administrator rights shows the UAC prompt instead of failing.
- `install.cleanup.removeFiles` removes the old uninstaller (`unins000.exe`), `install.startMenuFolder` keeps a Start
  menu folder, `options[].detect` updates an app-managed autostart in its current state, `options[].quietDefault`
  keeps scripted first installs from doing what a checkbox offers.
- `{InstallDir}\…` in uninstall data paths for logs and caches the app writes into its own folder.

### Building packages

- `fluentsetup` CLI: `build`, `validate --json` (codes and field paths), `inspect --verify`, `init`, `locale add`,
  `guide` (the complete authoring guide, also for AI tools) and `schema`.
- `$(Name)` variables in the project file, set from CI with `fluentsetup build -D Version=1.2.3`.
- WinUI 3 Builder app that edits every setting of the project file, with live validation, file preview, installer
  preview, build history and package inspection.
- GitHub Action: `uses: TIANLI0/FluentSetup@v1` installs the CLI on a Windows runner.
- Updates of FluentSetup itself: the Builder checks GitHub Releases once a day (can be turned off in Settings) and
  installs a new version with a progress window, then opens again; `fluentsetup update [--check]` on the command line.
  The download must match `SHA256SUMS.txt` and GitHub's own digest.
