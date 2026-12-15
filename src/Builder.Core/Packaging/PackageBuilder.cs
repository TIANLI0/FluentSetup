using System.Diagnostics;
using System.Runtime.CompilerServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using FluentSetup.Builder.Core.Model;
using FluentSetup.Builder.Core.Prerequisites;
using FluentSetup.Builder.Core.Validation;
using ZstdSharp;
using ZstdSharp.Unsafe;

namespace FluentSetup.Builder.Core.Packaging;

public enum BuildStage { Validating, Collecting, Compressing, Writing, Signing, Verifying, Completed }

public sealed record BuildProgress(BuildStage Stage, double Fraction, string Message);

public sealed class BuildOptions
{
    public string? OutputDirectory { get; set; }
    public string? Architecture { get; set; }
    /// <summary>Variants to include (overrides output.variants); null = as configured.</summary>
    public List<string>? Variants { get; set; }
    /// <summary>null = as configured in the project.</summary>
    public bool? Sign { get; set; }
    public string? RuntimeRoot { get; set; }
    /// <summary>$(Name) values that override the project's "variables" (fsetup build -D Name=Value).</summary>
    public Dictionary<string, string>? Defines { get; set; }
    public bool VerifyOutput { get; set; } = true;
    public Action<string>? Log { get; set; }
    /// <summary>Download official prerequisite installers again even if the cached copy is less than a day old.</summary>
    public bool RefreshInstallers { get; set; }
    /// <summary>Test builds only: the installer honours FLUENTSETUP_TEST_FAULT_AFTER and --ui-simulate.</summary>
    public bool TestHooks { get; set; }
    /// <summary>Reuse compressed streams of earlier builds (<see cref="StreamCache"/>); false compresses everything.</summary>
    public bool UseCache { get; set; } = true;
}

/// <summary>An official prerequisite installer stored in the package (<c>"auto": "bundle"</c>).</summary>
public sealed record BundledInstaller(string Prerequisite, string FileName, string Url, string Sha256, long Size, DateTimeOffset Downloaded, bool SignatureChecked);

public sealed class SizeBreakdown
{
    public long Stub { get; set; }
    public long WinUiFrontEnd { get; set; }
    public long Header { get; set; }
    public long Footer { get; set; }
    public long Padding { get; set; }
    public long Signature { get; set; }
    public long PayloadCompressed { get; set; }
    public long PayloadRaw { get; set; }
    public long Total { get; set; }
    /// <summary>Everything that is not the compressed payload.</summary>
    public long InstallerOverhead => Total - PayloadCompressed;
}

public sealed class BuildReport
{
    public bool Success { get; set; }
    public string? Error { get; set; }
    public string? OutputPath { get; set; }
    public string AppId { get; set; } = "";
    public string AppName { get; set; } = "";
    public string Version { get; set; } = "";
    public string Architecture { get; set; } = "";
    public int FileCount { get; set; }
    public int StreamCount { get; set; }
    /// <summary>Streams taken from the stream cache instead of being compressed again.</summary>
    public int CachedStreams { get; set; }
    public bool IncludesWinUI { get; set; }
    public bool Signed { get; set; }
    public SizeBreakdown Sizes { get; set; } = new();
    public DateTimeOffset StartedAt { get; set; }
    public DateTimeOffset FinishedAt { get; set; }
    public double DurationSeconds => (FinishedAt - StartedAt).TotalSeconds;
    public List<Diagnostic> Diagnostics { get; set; } = [];
    public string? Sha256 { get; set; }
    /// <summary>Official prerequisite installers stored in the package.</summary>
    public List<BundledInstaller> BundledInstallers { get; set; } = [];
    /// <summary>The installer writes a signed uninstall.exe (signing.signUninstaller).</summary>
    public bool UninstallerSigned { get; set; }
    /// <summary>Files of the app signed for the package (signing.files).</summary>
    public int SignedFiles { get; set; }
}

public sealed class BuildFailedException(string message, IEnumerable<Diagnostic>? diagnostics = null) : Exception(message)
{
    public IReadOnlyList<Diagnostic> Diagnostics { get; } = diagnostics?.ToList() ?? [];
}

/// <summary>Turns a project into Setup.exe: validate → collect → hash+compress → write container → sign → verify.</summary>
public sealed class PackageBuilder
{
    private const long SolidBlockBytes = 32L * 1024 * 1024;
    private const long MinBlockBytes = 16L * 1024 * 1024;
    private const long OwnStreamBytes = 16L * 1024 * 1024;

    public async Task<BuildReport> BuildAsync(SetupProject project, string projectPath, BuildOptions options,
                                              IProgress<BuildProgress>? progress = null, CancellationToken cancellationToken = default)
    {
        var report = new BuildReport { StartedAt = DateTimeOffset.Now, AppId = project.App.Id, AppName = project.App.Name, Version = project.App.Version };
        var log = options.Log ?? (_ => { });
        var tempDir = Path.Combine(Path.GetTempPath(), "FluentSetup-build-" + Guid.NewGuid().ToString("N")[..12]);
        string? partial = null;
        try
        {
            await Task.Run(() => Build(project, projectPath, options, report, tempDir, p => partial = p, progress, log, cancellationToken), cancellationToken)
                .ConfigureAwait(false);
            report.Success = true;
        }
        catch (OperationCanceledException)
        {
            report.Error = "Build cancelled.";
            throw;
        }
        catch (BuildFailedException ex)
        {
            report.Error = ex.Message;
            report.Diagnostics.AddRange(ex.Diagnostics.Where(d => !report.Diagnostics.Contains(d)));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or InvalidDataException or System.ComponentModel.Win32Exception or JsonException)
        {
            report.Error = ex.Message;
        }
        finally
        {
            report.FinishedAt = DateTimeOffset.Now;
            try { if (Directory.Exists(tempDir)) Directory.Delete(tempDir, recursive: true); } catch (IOException) { }
            if (!report.Success && partial is not null) { try { File.Delete(partial); } catch (IOException) { } }
        }
        return report;
    }

    /// <summary>The variants that go into this package: --variant, else output.variants, else all.</summary>
    internal static List<VariantSettings> SelectedVariants(SetupProject project, BuildOptions options)
    {
        var wanted = options.Variants is { Count: > 0 } ? options.Variants : project.Output.Variants;
        var all = project.Files.Variants;
        if (wanted.Count == 0) return [.. all];
        var missing = wanted.Where(id => all.All(v => v.Id != id)).ToList();
        if (missing.Count > 0)
            throw new BuildFailedException($"Unknown variant: {string.Join(", ", missing)}.", [Diagnostic.Create(Severity.Error, "FS1662", "output.variants", $"No variant {string.Join(", ", missing)} in files.variants.")]);
        return [.. all.Where(v => wanted.Contains(v.Id))];
    }
    /// <summary>
    /// The text of every row of ui.licenseList, in group and row order (null = no list): its files read as UTF-8 without a
    /// BOM and with LF line ends; with more than one file each follows a separator line with the file's name.
    /// </summary>
    internal static string[]? ReadLicenseList(SetupProject project, string projectDir)
    {
        if (project.Ui.LicenseList is not { } list) return null;
        var texts = new List<string>();
        foreach (var item in list.Groups.SelectMany(g => g.Items))
        {
            var sb = new StringBuilder();
            foreach (var file in item.Files)
            {
                var path = ProjectValidator.Resolve(projectDir, file);
                var text = File.ReadAllText(path, new UTF8Encoding(false)).Replace("\r\n", "\n");
                if (item.Files.Count > 1) sb.Append(sb.Length == 0 ? "" : "\n\n").Append("--- ").Append(Path.GetFileName(path)).Append(" ---\n\n");
                sb.Append(text.TrimEnd('\n'));
            }
            texts.Add(sb.ToString());
        }
        return [.. texts];
    }

    private static void Build(SetupProject project, string projectPath, BuildOptions options, BuildReport report, string tempDir,
                              Action<string> setPartial, IProgress<BuildProgress>? progress, Action<string> log, CancellationToken ct)
    {
        var sw = Stopwatch.StartNew();
        var projectDir = Path.GetDirectoryName(Path.GetFullPath(projectPath))!;
        var arch = options.Architecture ?? project.Output.Architecture;
        report.Architecture = arch;
        var assets = new RuntimeAssets(options.RuntimeRoot);

        // ---- validate ------------------------------------------------------------------------------------------
        progress?.Report(new(BuildStage.Validating, 0, "Validating project"));
        var variableDiagnostics = new DiagnosticBag();
        project = ProjectVariables.Expand(project, options.Defines, variableDiagnostics);
        // --arch overrides the project's architecture everywhere (file name, update asset, validation), on the
        // expanded copy only: the caller's project is not changed.
        project.Output.Architecture = arch;
        report.AppId = project.App.Id;
        report.AppName = project.App.Name;
        report.Version = project.App.Version;
        var diagnostics = ProjectValidator.Validate(project, projectDir);
        diagnostics = SigningValidator.ForBuild(diagnostics, project.Signing, projectDir, options.Sign ?? project.Signing.Enabled);
        diagnostics.AddRange(variableDiagnostics.Items);
        report.Diagnostics.AddRange(diagnostics.Items);
        if (!assets.HasStub(arch)) diagnostics.Error("FS2001", "output.architecture", $"The installer runtime for {arch} is missing: {assets.StubPath(arch)}");
        var includeUi = project.Output.IncludeWinUI && assets.HasUi(arch);
        if (project.Output.IncludeWinUI && !includeUi)
        {
            diagnostics.Warning("FS2002", "output.includeWinUI", $"The WinUI front end for {arch} is not available; the package will use the Win32 interface only.");
        }
        report.IncludesWinUI = includeUi;
        if (diagnostics.HasErrors)
        {
            report.Diagnostics.Clear();
            report.Diagnostics.AddRange(diagnostics.Items);
            throw new BuildFailedException("The project has errors.", diagnostics.Items);
        }

        // ---- collect -------------------------------------------------------------------------------------------
        progress?.Report(new(BuildStage.Collecting, 0, "Collecting files"));
        var variants = SelectedVariants(project, options);
        var collected = FileCollector.Collect(project, projectDir, variants, ct);
        report.Diagnostics.Clear();
        report.Diagnostics.AddRange(diagnostics.Items);
        report.Diagnostics.AddRange(collected.Diagnostics.Items);
        var fileChecks = new DiagnosticBag();
        ExtensionValidator.ValidateAgainstFiles(project, collected.Files, fileChecks);
        report.Diagnostics.AddRange(fileChecks.Items);
        if (collected.Diagnostics.HasErrors || fileChecks.HasErrors) throw new BuildFailedException("Some files cannot be installed.", report.Diagnostics);
        report.FileCount = collected.Files.Count;
        Directory.CreateDirectory(tempDir);
        if ((options.Sign ?? project.Signing.Enabled) && project.Signing.Files.Count > 0)
        {
            progress?.Report(new(BuildStage.Signing, 0, "Signing the app's programs"));
            report.SignedFiles = SignAppFiles(project, projectDir, collected, tempDir, options.UseCache, report, log);
        }
        report.Sizes.PayloadRaw = collected.TotalSize;

        // Official prerequisite installers to store in the package ("auto": "bundle"), downloaded or from the cache.
        var bundled = new Dictionary<PrerequisiteSource, string>(ReferenceEqualityComparer.Instance);
        var redistFiles = new List<CollectedFile>();
        foreach (var (source, field, kind, version, runtime, vcArch) in OfficialInstallers.Sources(project))
        {
            if (source.Auto != "bundle" || !string.IsNullOrEmpty(source.Installer)) continue;
            if (source.Variants.Count > 0 && variants.Count > 0 && !source.Variants.Any(id => variants.Any(v => v.Id == id))) continue;
            var official = OfficialInstallers.For(kind, arch, version, runtime, vcArch)
                ?? throw new BuildFailedException($"No official installer for {field}.", [Diagnostic.Create(Severity.Error, "FS2004", field + ".auto", "No official installer for this prerequisite.")]);
            CachedInstaller cached;
            try
            {
                cached = InstallerCache.Get(official, options.RefreshInstallers, log, ct);
            }
            catch (InvalidDataException ex)
            {
                throw new BuildFailedException(ex.Message, [Diagnostic.Create(Severity.Error, "FS2004", field + ".auto", ex.Message)]);
            }
            bundled[source] = official.FileName;
            if (redistFiles.All(f => !f.RelativePath.Equals(official.FileName, StringComparison.OrdinalIgnoreCase)))
            {
                redistFiles.Add(new CollectedFile(cached.Path, official.FileName, cached.Size, false, 0));
                report.BundledInstallers.Add(new BundledInstaller(field, official.FileName, cached.Url, cached.Sha256, cached.Size, cached.Downloaded, cached.SignatureChecked));
            }
        }
        log($"Collected {collected.Files.Count:N0} files, {Format(collected.TotalSize)} in {sw.Elapsed.TotalSeconds:F1}s");

        // ---- compress ------------------------------------------------------------------------------------------
        var level = project.Output.Compression switch { "fast" => 3, "max" => 19, _ => 12 };
        // Long-distance matching over the whole block for "normal" (2^25 = 32 MiB, a block's size) and "max" (2^27, the
        // decoder's limit, for files of their own); "fast" keeps the level's defaults.
        var windowLog = project.Output.Compression switch { "fast" => 0, "max" => 27, _ => 25 };
        var fromCache = new StrongBox<int>();
        // Shared files first, then each variant's files in streams of their own: installing one variant never has to
        // decode another variant's data.
        var ordered = collected.Files
            .OrderBy(f => f.Variant, StringComparer.Ordinal)
            .ThenBy(f => Path.GetExtension(f.RelativePath.AsSpan(f.RelativePath.LastIndexOf('\\') + 1)).ToString(), StringComparer.OrdinalIgnoreCase)
            .ThenBy(f => f.RelativePath, StringComparer.OrdinalIgnoreCase).ToList();
        var blocks = new List<List<CollectedFile>>();
        var current = new List<CollectedFile>();
        long currentSize = 0;
        foreach (var f in ordered)
        {
            if (current.Count > 0 && current[0].Variant != f.Variant)
            {
                blocks.Add(current);
                current = [];
                currentSize = 0;
            }
            if (f.Size >= OwnStreamBytes)
            {
                blocks.Add([f]);
                continue;
            }
            current.Add(f);
            currentSize += f.Size;
            // Block ends depend on the files themselves, not on the running total alone: past 16 MiB a block ends after
            // a file whose path hashes to a boundary (about one file in four), at 32 MiB in any case. A file that grows
            // or shrinks then only moves the ends up to the next boundary, and the blocks after it come out the same
            // as in the last build or release (stream cache, differential updates).
            if (currentSize >= SolidBlockBytes || (currentSize >= MinBlockBytes && IsBlockBoundary(f.RelativePath)))
            {
                blocks.Add(current);
                current = [];
                currentSize = 0;
            }
        }
        if (current.Count > 0) blocks.Add(current);

        byte[] icon = !string.IsNullOrEmpty(project.App.Icon)
            ? IconConverter.LoadAsIco(ProjectValidator.Resolve(projectDir, project.App.Icon))
            : File.Exists(assets.DefaultIcon) ? File.ReadAllBytes(assets.DefaultIcon) : [];
        // ui.banner travels in the front-end set; without the WinUI front end the set holds only the banner and the icon
        // (the Win32 interface reads the banner from it).
        string? bannerName = null;
        if (!string.IsNullOrEmpty(project.Ui.Banner)) bannerName = "banner" + Path.GetExtension(project.Ui.Banner).ToLowerInvariant();
        List<CollectedFile>? uiFiles = null;
        if (includeUi || bannerName is not null)
        {
            uiFiles = includeUi ? assets.UiFiles(arch).Select(f => new CollectedFile(f, Path.GetFileName(f), new FileInfo(f).Length, false, 0)).ToList() : [];
            if (icon.Length > 0)
            {
                var iconTemp = Path.Combine(tempDir, "app.ico");
                File.WriteAllBytes(iconTemp, icon);
                uiFiles.Add(new CollectedFile(iconTemp, "app.ico", icon.Length, false, 0));
            }
            if (bannerName is not null)
            {
                var banner = ProjectValidator.Resolve(projectDir, project.Ui.Banner);
                uiFiles.Add(new CollectedFile(banner, bannerName, new FileInfo(banner).Length, false, 0));
            }
        }
        // The front end (level 19, single-threaded) and the bundled installers are compressed while the payload blocks
        // are: on their own afterwards they would leave all but one core idle.
        var uiTask = uiFiles is null
            ? Task.FromResult<CompressedStream?>(null)
            : Task.Run<CompressedStream?>(() => CompressFiles(uiFiles, Path.Combine(tempDir, "ui.zst"), 19, 0, 27, false, options.UseCache, fromCache, _ => { }, ct), ct);
        // Bundled installers are already compressed: a fast level, one stream each so setup decodes only the one it needs.
        var redistTask = Task.Run(() => redistFiles.Select((f, i) => CompressFiles([f], Path.Combine(tempDir, $"redist-{i}.zst"), 3, 0, 0, false, options.UseCache, fromCache, _ => { }, ct)).ToArray(), ct);

        var results = new CompressedStream[blocks.Count];
        long done = 0;
        var total = Math.Max(1, collected.TotalSize);
        progress?.Report(new(BuildStage.Compressing, 0, $"Compressing {collected.Files.Count:N0} files"));
        try
        {
            Parallel.For(0, blocks.Count, new ParallelOptions { CancellationToken = ct, MaxDegreeOfParallelism = Environment.ProcessorCount }, i =>
            {
                var workers = blocks[i].Count == 1 && blocks[i][0].Size >= OwnStreamBytes ? Math.Min(4, Environment.ProcessorCount) : 0;
                results[i] = CompressFiles(blocks[i], Path.Combine(tempDir, $"block-{i}.zst"), level, workers, windowLog, project.Output.CodeFilter, options.UseCache, fromCache, n =>
                {
                    var now = Interlocked.Add(ref done, n);
                    progress?.Report(new(BuildStage.Compressing, (double)now / total, $"Compressing ({Format(now)} of {Format(total)})"));
                }, ct);
            });
        }
        finally
        {
            // Never leave a task writing into tempDir while BuildAsync deletes it.
            try { Task.WaitAll(uiTask, redistTask); } catch (AggregateException) { }
        }
        var ui = uiTask.GetAwaiter().GetResult();
        var redist = redistTask.GetAwaiter().GetResult();
        report.StreamCount = results.Length;
        report.CachedStreams = fromCache.Value;
        if (options.UseCache) StreamCache.Prune();
        log($"Compressed to {Format(results.Sum(r => r.CompressedSize))} in {sw.Elapsed.TotalSeconds:F1}s (level {level}, {blocks.Count} streams, {fromCache.Value} from the cache)");

        // ---- write ---------------------------------------------------------------------------------------------
        progress?.Report(new(BuildStage.Writing, 0, "Writing Setup.exe"));
        var outputDir = ProjectValidator.Resolve(projectDir, options.OutputDirectory ?? project.Output.Directory);
        Directory.CreateDirectory(outputDir);
        var outputName = ProjectValidator.ExpandFileName(project.Output.FileName, project);
        var outputPath = Path.Combine(outputDir, outputName);
        var partial = Path.Combine(outputDir, $".{outputName}.{Guid.NewGuid():N}.partial");
        setPartial(partial);
        File.Copy(assets.StubPath(arch), partial, overwrite: true);
        File.SetAttributes(partial, FileAttributes.Normal);
        PeResources.Apply(partial, icon.Length > 0 ? icon : null, new PeResources.VersionInfo(
            ProductName: project.App.Name,
            CompanyName: project.App.Publisher,
            FileDescription: $"{project.App.Name} Setup",
            ProductVersion: project.App.Version,
            OriginalFilename: outputName,
            Copyright: string.IsNullOrEmpty(project.App.Publisher) ? "" : $"© {project.App.Publisher}"));
        report.Sizes.Stub = new FileInfo(partial).Length;

        using (var output = new FileStream(partial, FileMode.Open, FileAccess.ReadWrite, FileShare.None))
        {
            output.Seek(0, SeekOrigin.End);
            Pad8(output, report.Sizes);
            var overlayStart = output.Position;
            StreamRecord? uiRecord = null;
            if (ui is not null)
            {
                uiRecord = AppendStream(output, ui, overlayStart, report.Sizes);
                report.Sizes.WinUiFrontEnd = ui.CompressedSize;
            }
            var payloadRecords = new List<StreamRecord>();
            foreach (var r in results)
            {
                ct.ThrowIfCancellationRequested();
                payloadRecords.Add(AppendStream(output, r, overlayStart, report.Sizes));
            }
            report.Sizes.PayloadCompressed = results.Sum(r => r.CompressedSize);
            var redistRecords = redist.Select(r => AppendStream(output, r, overlayStart, report.Sizes)).ToList();
            report.Sizes.PayloadCompressed += redist.Sum(r => r.CompressedSize);

            var license = string.IsNullOrEmpty(project.Ui.License) ? "" : File.ReadAllText(ProjectValidator.Resolve(projectDir, project.Ui.License));
            var texts = Localization.Load(project, projectDir);
            var licenses = texts.LicenseFiles.ToDictionary(kv => kv.Key, kv => File.ReadAllText(kv.Value));
            var licenseList = ReadLicenseList(project, projectDir);
            var headerJson = HeaderWriter.Write(project, texts, variants, arch, license, licenses, licenseList, payloadRecords, results, collected.Directories, uiRecord, ui,
                                                includeUi, bannerName, bundled, redistRecords, redist, options.TestHooks, null);
            if ((options.Sign ?? project.Signing.Enabled) && project.Signing.SignUninstaller)
            {
                // The uninstaller is derived from this header, signed, and described in the final header.
                output.Flush();
                progress?.Report(new(BuildStage.Signing, 0, "Signing the uninstaller"));
                var stubBytes = new byte[overlayStart];
                var end = output.Position;
                output.Position = 0;
                output.ReadExactly(stubBytes);
                output.Position = end;
                var image = UninstallerImage.Create(project, projectDir, stubBytes, overlayStart, headerJson, ui is null ? [] : [ui.TempFile], tempDir, log);
                headerJson = HeaderWriter.Write(project, texts, variants, arch, license, licenses, licenseList, payloadRecords, results, collected.Directories, uiRecord, ui,
                                                includeUi, bannerName, bundled, redistRecords, redist, options.TestHooks, image);
                report.UninstallerSigned = true;
            }
            // Most of a large header is incompressible file hashes: level 19 costs ~10x the time of 12 for a few percent.
            var headerCompressed = new Compressor(project.Output.Compression == "max" ? 19 : 12).Wrap(headerJson).ToArray();
            var headerOffset = output.Position - overlayStart;
            output.Write(headerCompressed);
            report.Sizes.Header = headerCompressed.Length;
            Pad8(output, report.Sizes);
            var footer = PackageFormat.EncodeFooter(new PackageFormat.Footer(PackageFormat.FormatVersion, PackageFormat.FlagHeaderCompressed,
                (ulong)overlayStart, (ulong)headerOffset, (ulong)headerCompressed.Length, (ulong)headerJson.Length, SHA256.HashData(headerCompressed)));
            output.Write(footer);
            report.Sizes.Footer = footer.Length;
            output.Flush(flushToDisk: true);
        }
        log($"Wrote the container in {sw.Elapsed.TotalSeconds:F1}s");

        // ---- sign ----------------------------------------------------------------------------------------------
        if (options.Sign ?? project.Signing.Enabled)
        {
            progress?.Report(new(BuildStage.Signing, 0, "Signing"));
            var before = new FileInfo(partial).Length;
            Signer.Sign(project.Signing, projectDir, partial, project.App.Name, log);
            report.Signed = true;
            report.Sizes.Signature = new FileInfo(partial).Length - before;
        }

        // ---- verify --------------------------------------------------------------------------------------------
        if (options.VerifyOutput)
        {
            progress?.Report(new(BuildStage.Verifying, 0, "Verifying"));
            var info = PackageInspector.Inspect(partial, verifyStreams: true);
            if (info.Problems.Count > 0) throw new BuildFailedException("The written package failed verification: " + string.Join("; ", info.Problems));
            log($"Verified in {sw.Elapsed.TotalSeconds:F1}s");
        }

        // Hashed before it gets its .exe name: opening a fresh executable makes real-time scanners read it all first.
        using (var fs = new FileStream(partial, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20, FileOptions.SequentialScan))
        {
            report.Sizes.Total = fs.Length;
            report.Sha256 = PackageFormat.Hex(SHA256.HashData(fs));
        }
        File.Move(partial, outputPath, overwrite: true);
        report.OutputPath = outputPath;
        progress?.Report(new(BuildStage.Completed, 1, "Done"));
        log($"Wrote {outputPath} ({Format(report.Sizes.Total)}) in {sw.Elapsed.TotalSeconds:F1}s");
    }

    // ---- helpers ---------------------------------------------------------------------------------------------------

    /// <summary>
    /// signing.files: copies the matching programs that carry no signature yet into the build's temporary folder, signs
    /// them there in one batch and puts the signed copies into the package in place of the originals. Signed copies are
    /// kept in the stream cache, keyed by the unsigned file's SHA-256 and the signing configuration: an unchanged program
    /// is not signed again (a new timestamp would change its bytes, so streams, differential updates and the installer's
    /// "unchanged file" check would all see a new file on every build).
    /// </summary>
    private static int SignAppFiles(SetupProject project, string projectDir, CollectionResult collected, string tempDir, bool useCache,
                                    BuildReport report, Action<string> log)
    {
        var identity = useCache ? Signer.CacheIdentity(project.Signing, projectDir, project.App.Name) : null;
        var toSign = new List<(string Copy, string? Key)>();
        var reused = 0;
        var globs = project.Signing.Files.Where(p => !string.IsNullOrWhiteSpace(p)).Select(p => new Glob(p)).ToList();
        var picked = new List<(int Index, string Copy)>();
        var folder = Path.Combine(tempDir, "signed");
        for (var i = 0; i < collected.Files.Count; i++)
        {
            var f = collected.Files[i];
            if (!Glob.MatchesAny(globs, f.RelativePath)) continue;
            long certificates;
            try
            {
                using var fs = File.OpenRead(f.SourcePath);
                certificates = PackageFormat.ReadSecurityDirectory(fs).Offset;
            }
            catch (InvalidDataException)
            {
                report.Diagnostics.Add(Diagnostic.Create(Severity.Warning, "FS2005", "signing.files", $"{f.RelativePath} is not a Windows program or DLL and is not signed."));
                continue;
            }
            if (certificates != 0)
            {
                log($"{f.RelativePath} is signed already");
                continue;
            }
            var copy = Path.Combine(folder, picked.Count.ToString(System.Globalization.CultureInfo.InvariantCulture), Path.GetFileName(f.RelativePath));
            Directory.CreateDirectory(Path.GetDirectoryName(copy)!);
            string? key = null;
            if (identity is not null)
            {
                byte[] unsigned;
                using (var fs = File.OpenRead(f.SourcePath)) unsigned = SHA256.HashData(fs);
                key = Convert.ToHexStringLower(SHA256.HashData(Encoding.UTF8.GetBytes(identity + ";" + Convert.ToHexStringLower(unsigned))));
                if (StreamCache.TryGet(key, copy, StreamCache.SignedExtension) is not null)
                {
                    if (Signer.IsSigned(copy))
                    {
                        picked.Add((i, copy));
                        reused++;
                        continue;
                    }
                    File.Delete(copy);
                }
            }
            File.Copy(f.SourcePath, copy);
            File.SetAttributes(copy, FileAttributes.Normal);
            picked.Add((i, copy));
            toSign.Add((copy, key));
        }
        if (picked.Count == 0)
        {
            report.Diagnostics.Add(Diagnostic.Create(Severity.Warning, "FS2006", "signing.files", "No file to sign: the patterns match no unsigned program or DLL of the package."));
            return 0;
        }
        if (reused > 0) log($"{reused} of the app's files signed by an earlier build (cache)");
        if (toSign.Count > 0)
        {
            log($"Signing {toSign.Count} of the app's files");
            Signer.Sign(project.Signing, projectDir, toSign.Select(p => p.Copy).ToList(), project.App.Name, log);
            foreach (var (copy, key) in toSign)
            {
                if (key is null) continue;
                byte[] sha;
                using (var fs = File.OpenRead(copy)) sha = SHA256.HashData(fs);
                StreamCache.Put(key, copy, sha, StreamCache.SignedExtension);
            }
        }
        foreach (var (index, copy) in picked)
        {
            var f = collected.Files[index];
            collected.Files[index] = f with { SourcePath = copy, Size = new FileInfo(copy).Length };
        }
        return picked.Count;
    }

    internal sealed record FileEntry(CollectedFile File, long Offset, byte[] Sha256, BranchFilterKind Filter = BranchFilterKind.None);

    internal sealed class CompressedStream
    {
        public required string TempFile { get; init; }
        public required List<FileEntry> Files { get; init; }
        public long RawSize { get; init; }
        public long CompressedSize { get; init; }
        public required byte[] Sha256 { get; init; }
    }

    internal sealed record StreamRecord(long Offset, long Size, long RawSize, byte[] Sha256);

    /// <summary>
    /// One stream of <paramref name="files"/>. <paramref name="windowLog"/> 0 keeps the level's defaults; otherwise the
    /// window and long-distance matching are set (the decoder accepts windows up to 2^27). With
    /// <paramref name="useCache"/> the files are hashed first and a stream of an earlier build with the same content and
    /// parameters is used as it is (<paramref name="cached"/> counts those). With <paramref name="codeFilter"/>, x86/x64
    /// and Arm64 programs go through their branch filter first (<see cref="BranchFilterState"/>), checked by decoding.
    /// </summary>
    private static CompressedStream CompressFiles(List<CollectedFile> files, string tempFile, int level, int workers, int windowLog, bool codeFilter,
                                                  bool useCache, StrongBox<int> cached, Action<long> onBytes, CancellationToken ct)
    {
        var filters = files.Select(f => codeFilter ? BranchFilterState.For(f.SourcePath) : BranchFilterKind.None).ToArray();
        byte[][]? hashes = null;
        string? key = null;
        if (useCache)
        {
            hashes = files.Select(f => HashFile(f, ct)).ToArray();
            key = StreamCache.Key(level, workers, windowLog, files.Select((f, i) => (f.Size, hashes[i])).ToList(), string.Concat(filters.Select(k => (int)k)));
            if (StreamCache.TryGet(key, tempFile) is { } hit)
            {
                var hitEntries = new List<FileEntry>(files.Count);
                long offset = 0;
                for (var i = 0; i < files.Count; i++)
                {
                    hitEntries.Add(new FileEntry(files[i], offset, hashes[i], filters[i]));
                    offset += files[i].Size;
                }
                onBytes(offset);
                Interlocked.Increment(ref cached.Value);
                return new CompressedStream { TempFile = tempFile, Files = hitEntries, RawSize = offset, CompressedSize = hit.Size, Sha256 = hit.Sha256 };
            }
        }
        var entries = new List<FileEntry>(files.Count);
        long raw = 0;
        CompressedStream result;
        using (var fileOut = new FileStream(tempFile, FileMode.CreateNew, FileAccess.Write, FileShare.None, 1 << 16))
        using (var hashOut = new HashingStream(fileOut))
        {
            using (var zstd = new CompressionStream(hashOut, level, 1 << 20, leaveOpen: true))
            {
                if (workers > 1) zstd.SetParameter(ZSTD_cParameter.ZSTD_c_nbWorkers, workers);
                if (windowLog > 0)
                {
                    zstd.SetParameter(ZSTD_cParameter.ZSTD_c_windowLog, windowLog);
                    zstd.SetParameter(ZSTD_cParameter.ZSTD_c_enableLongDistanceMatching, 1);
                }
                zstd.SetPledgedSrcSize((ulong)files.Sum(f => f.Size));
                var buffer = new byte[1 << 20];
                for (var i = 0; i < files.Count; i++)
                {
                    var f = files[i];
                    using var input = new FileStream(f.SourcePath, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 16, FileOptions.SequentialScan);
                    if (input.Length != f.Size) throw new BuildFailedException($"'{f.SourcePath}' changed while the package was being built.");
                    using var sha = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
                    var filter = new BranchFilterState(filters[i], encode: true);
                    using var check = filters[i] == BranchFilterKind.None ? null : new BranchFilterCheck(filters[i]);
                    long left = f.Size;
                    var carry = 0;  // bytes the filter needs again with the next chunk (at most 4)
                    while (left > 0 || carry > 0)
                    {
                        ct.ThrowIfCancellationRequested();
                        var n = left > 0 ? input.Read(buffer, carry, (int)Math.Min(buffer.Length - carry, left)) : 0;
                        if (n == 0 && left > 0) throw new BuildFailedException($"'{f.SourcePath}' became shorter while the package was being built.");
                        sha.AppendData(buffer, carry, n);
                        left -= n;
                        var avail = carry + n;
                        var ready = filter.Process(buffer.AsSpan(0, avail), left == 0);
                        zstd.Write(buffer, 0, ready);
                        check?.Add(buffer.AsSpan(0, ready), left == 0 && ready == avail);
                        buffer.AsSpan(ready, avail - ready).CopyTo(buffer);
                        carry = avail - ready;
                        onBytes(n);
                    }
                    var digest = sha.GetHashAndReset();
                    if (hashes is not null && !digest.AsSpan().SequenceEqual(hashes[i])) throw new BuildFailedException($"'{f.SourcePath}' changed while the package was being built.");
                    if (check is not null && !check.Finish().AsSpan().SequenceEqual(digest))
                        throw new BuildFailedException($"The branch filter could not be undone for '{f.SourcePath}' (internal error; set output.codeFilter to false).");
                    entries.Add(new FileEntry(f, raw, digest, filters[i]));
                    raw += f.Size;
                }
            }
            hashOut.Flush();
            result = new CompressedStream
            {
                TempFile = tempFile,
                Files = entries,
                RawSize = raw,
                CompressedSize = hashOut.Length,
                Sha256 = hashOut.GetHash(),
            };
        }
        if (key is not null) StreamCache.Put(key, tempFile, result.Sha256);
        return result;
    }

    private static byte[] HashFile(CollectedFile f, CancellationToken ct)
    {
        ct.ThrowIfCancellationRequested();
        using var input = new FileStream(f.SourcePath, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20, FileOptions.SequentialScan);
        if (input.Length != f.Size) throw new BuildFailedException($"'{f.SourcePath}' changed while the package was being built.");
        return SHA256.HashData(input);
    }

    /// <summary>About one path in four, decided by the path alone (case-insensitive), so it is the same in every build.</summary>
    internal static bool IsBlockBoundary(string relativePath)
    {
        Span<byte> digest = stackalloc byte[32];
        SHA256.HashData(Encoding.UTF8.GetBytes(relativePath.ToLowerInvariant()), digest);
        return (digest[0] & 3) == 0;
    }

    private static StreamRecord AppendStream(FileStream output, CompressedStream s, long overlayStart, SizeBreakdown sizes)
    {
        var offset = output.Position - overlayStart;
        using (var input = File.OpenRead(s.TempFile)) input.CopyTo(output, 1 << 20);
        Pad8(output, sizes);
        return new StreamRecord(offset, s.CompressedSize, s.RawSize, s.Sha256);
    }

    private static void Pad8(Stream s, SizeBreakdown sizes)
    {
        var pad = (int)((8 - s.Position % 8) % 8);
        if (pad > 0)
        {
            s.Write(new byte[pad]);
            sizes.Padding += pad;
        }
    }

    public static string Format(long bytes)
    {
        string[] units = ["B", "KB", "MB", "GB", "TB"];
        double v = bytes;
        var u = 0;
        while (v >= 1024 && u < units.Length - 1) { v /= 1024; u++; }
        return u == 0 ? $"{bytes} B" : $"{v:0.##} {units[u]}";
    }

    /// <summary>Write-through stream computing SHA-256 and length of everything written.</summary>
    private sealed class HashingStream(Stream inner) : Stream
    {
        private readonly IncrementalHash _hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        private long _length;
        public override bool CanRead => false;
        public override bool CanSeek => false;
        public override bool CanWrite => true;
        public override long Length => _length;
        public override long Position { get => _length; set => throw new NotSupportedException(); }
        public override void Flush() => inner.Flush();
        public override int Read(byte[] buffer, int offset, int count) => throw new NotSupportedException();
        public override long Seek(long offset, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count)
        {
            _hash.AppendData(buffer, offset, count);
            inner.Write(buffer, offset, count);
            _length += count;
        }
        public override void Write(ReadOnlySpan<byte> buffer)
        {
            _hash.AppendData(buffer);
            inner.Write(buffer);
            _length += buffer.Length;
        }
        public byte[] GetHash() => _hash.GetHashAndReset();
        protected override void Dispose(bool disposing)
        {
            if (disposing) _hash.Dispose();
            base.Dispose(disposing);
        }
    }

    /// <summary>Package header (see docs/package-format.md and src/Install.Core/package.cpp).</summary>
    internal static class HeaderWriter
    {
        public static byte[] Write(SetupProject p, Localization.Texts texts, IReadOnlyList<VariantSettings> variants, string arch, string license, Dictionary<string, string> licenses, string[]? licenseList, List<StreamRecord> payload, CompressedStream[] payloadStreams,
                                   List<string> directories, StreamRecord? uiRecord, CompressedStream? ui, bool includeUi, string? bannerName,
                                   IReadOnlyDictionary<PrerequisiteSource, string> bundled, List<StreamRecord> redistRecords, CompressedStream[] redist,
                                   bool testHooks, UninstallerImage.Image? uninstallerImage)
        {
            using var ms = new MemoryStream();
            using (var w = new Utf8JsonWriter(ms, new JsonWriterOptions { Encoder = System.Text.Encodings.Web.JavaScriptEncoder.UnsafeRelaxedJsonEscaping }))
            {
                w.WriteStartObject();
                w.WriteNumber("format", 1);
                w.WriteString("kind", "setup");
                w.WriteStartObject("app");
                w.WriteString("id", p.App.Id);
                w.WriteString("name", p.App.Name);
                w.WriteString("publisher", p.App.Publisher);
                w.WriteString("version", p.App.Version);
                w.WriteString("description", p.App.Description);
                w.WriteString("website", p.App.Website);
                if (p.App.SupportUrl.Length > 0) w.WriteString("supportUrl", p.App.SupportUrl);
                if (p.App.ReleaseNotesUrl.Length > 0) w.WriteString("releaseNotesUrl", p.App.ReleaseNotesUrl);
                if (p.App.Links.Count > 0)
                {
                    w.WriteStartArray("links");
                    foreach (var link in p.App.Links)
                    {
                        w.WriteStartObject();
                        w.WriteString("url", link.Url);
                        if (link.Label.Count > 0) WriteLocalized(w, "label", link.Label);
                        w.WriteEndObject();
                    }
                    w.WriteEndArray();
                }
                w.WriteString("mainExecutable", string.IsNullOrEmpty(p.App.MainExecutable) ? "" : p.App.MainExecutable.Replace('/', '\\'));
                w.WriteString("architecture", arch);
                w.WriteNumber("minWindowsBuild", p.Install.MinWindowsBuild);
                if (p.App.AppUserModelId.Length > 0) w.WriteString("appUserModelId", p.App.AppUserModelId);
                if (p.App.ToastActivatorClsid.Length > 0) w.WriteString("toastActivatorClsid", p.App.ToastActivatorClsid);
                w.WriteEndObject();

                w.WriteStartObject("install");
                w.WriteString("scope", p.Install.Scope);
                w.WriteString("defaultScope", p.Install.DefaultScope);
                w.WriteString("userDir", p.Install.UserDir);
                w.WriteString("machineDir", p.Install.MachineDir);
                w.WriteBoolean("allowCustomDir", p.Install.AllowCustomDir);
                w.WriteString("desktopShortcut", p.Install.DesktopShortcut);
                w.WriteString("startMenuShortcut", p.Install.StartMenuShortcut);
                w.WriteString("launchAfterInstall", p.Install.LaunchAfterInstall);
                w.WriteBoolean("allowDowngrade", p.Install.AllowDowngrade);
                w.WriteStartArray("closeProcesses");
                foreach (var n in p.Install.CloseProcesses) w.WriteStringValue(n);
                w.WriteEndArray();
                if (p.Install.AdoptExistingInstall) w.WriteString("adoptUninstallKey", p.App.Id);
                WriteStrings(w, "legacyUninstallKeys", p.Install.LegacyUninstallKeys);
                if (p.Install.LegacyMsi is { } msi && (msi.ProductCodes.Count > 0 || msi.UpgradeCodes.Count > 0))
                {
                    w.WriteStartObject("legacyMsi");
                    WriteStrings(w, "productCodes", msi.ProductCodes.Select(c => c.ToUpperInvariant()).Distinct());
                    WriteStrings(w, "upgradeCodes", msi.UpgradeCodes.Select(c => c.ToUpperInvariant()).Distinct());
                    w.WriteEndObject();
                }
                WriteStrings(w, "relaunchArgs", p.Install.RelaunchArguments);
                WriteStrings(w, "addToPath", p.Install.AddToPath.Select(x => x.Replace('/', '\\')));
                if (p.Install.CloseCommand is { Run.Length: > 0 } cc)
                {
                    w.WriteStartObject("closeCommand");
                    w.WriteString("run", cc.Run.Replace('/', '\\'));
                    WriteStrings(w, "args", cc.Arguments);
                    w.WriteEndObject();
                }
                WriteStrings(w, "ngen", p.Install.Ngen.Select(n => n.Replace('/', '\\')));
                w.WriteStartObject("cleanup");
                WriteStrings(w, "removeScheduledTasks", p.Install.Cleanup.RemoveScheduledTasks);
                WriteStrings(w, "removeRunValues", p.Install.Cleanup.RemoveRunValues);
                WriteStrings(w, "removeShortcuts", p.Install.Cleanup.RemoveShortcuts);
                WriteStrings(w, "removeUninstallKeys", p.Install.Cleanup.RemoveUninstallKeys);
                WriteStrings(w, "removeFiles", p.Install.Cleanup.RemoveFiles.Select(x => x.Replace('/', '\\')));
                w.WriteEndObject();
                if (!string.IsNullOrEmpty(p.Install.StartMenuFolder)) w.WriteString("startMenuFolder", p.Install.StartMenuFolder);
                w.WriteBoolean("appPaths", p.Install.AppPaths);
                w.WriteString("restartManager", p.Install.RestartManager);
                w.WriteString("lockedFiles", p.Install.LockedFiles);
                w.WriteEndObject();
                WriteExtensions(w, p, texts, variants, arch, bundled);
                IntegrationWriter.Write(w, p, texts);
                w.WriteStartArray("variants");
                if (variants.Count > 1)
                {
                    var defaultId = (variants.FirstOrDefault(v => v.Default) ?? variants[0]).Id;
                    foreach (var v in variants)
                    {
                        w.WriteStartObject();
                        w.WriteString("id", v.Id);
                        WriteLocalized(w, "label", texts.VariantLabels.GetValueOrDefault(v.Id) ?? v.Label);
                        WriteLocalized(w, "description", texts.VariantDescriptions.GetValueOrDefault(v.Id) ?? v.Description);
                        w.WriteBoolean("default", v.Id == defaultId);
                        w.WriteEndObject();
                    }
                }
                w.WriteEndArray();
                if (variants.Count > 1 && p.Files.VariantSelection == "auto") w.WriteString("variantSelection", "auto");

                w.WriteStartObject("ui");
                w.WriteString("title", p.Ui.Title);
                w.WriteString("welcomeText", p.Ui.WelcomeText);
                w.WriteString("finishText", p.Ui.FinishText);
                w.WriteString("theme", p.Ui.Theme);
                w.WriteString("backdrop", p.Ui.Backdrop);
                w.WriteBoolean("useSystemAccent", p.Ui.UseSystemAccent);
                w.WriteString("accentColor", p.Ui.AccentColor);
                w.WriteString("license", license);
                w.WriteStartObject("licenses");
                foreach (var (lang, text) in licenses) w.WriteString(lang, text);
                w.WriteEndObject();
                w.WriteString("licenseMode", p.Ui.LicenseMode);
                w.WriteString("licenseStyle", p.Ui.LicenseStyle);
                if (p.Ui.LicenseList is { } list && licenseList is not null && p.Ui.LicenseStyle is "inline" or "step") WriteLicenseList(w, list, licenseList);
                w.WriteString("defaultLanguage", p.Ui.DefaultLanguage);
                w.WriteStartArray("languages");
                foreach (var tag in p.Ui.Languages) w.WriteStringValue(tag);
                w.WriteEndArray();
                w.WriteBoolean("languagePicker", p.Ui.LanguagePicker);
                if (bannerName is not null) w.WriteString("banner", bannerName);
                w.WriteStartObject("strings");
                foreach (var (lang, table) in texts.Strings)
                {
                    w.WriteStartObject(lang);
                    foreach (var (k, v) in table) w.WriteString(k, v);
                    w.WriteEndObject();
                }
                w.WriteEndObject();
                w.WriteEndObject();

                w.WriteStartObject("payload");
                WriteStreams(w, payload);
                w.WriteStartArray("files");
                for (var s = 0; s < payloadStreams.Length; s++) WriteFiles(w, payloadStreams[s], s);
                w.WriteEndArray();
                w.WriteStartArray("directories");
                foreach (var d in directories) w.WriteStringValue(d);
                w.WriteEndArray();
                w.WriteEndObject();

                if (uiRecord is not null && ui is not null)
                {
                    w.WriteStartObject("frontend");
                    WriteStreams(w, [uiRecord]);
                    w.WriteStartArray("files");
                    WriteFiles(w, ui, 0);
                    w.WriteEndArray();
                    if (includeUi) w.WriteString("entry", "FluentSetup.UI.exe");
                    if (ui.Files.Any(f => f.File.RelativePath == "app.ico")) w.WriteString("icon", "app.ico");
                    w.WriteEndObject();
                }
                if (redist.Length > 0)
                {
                    w.WriteStartObject("redist");
                    WriteStreams(w, redistRecords);
                    w.WriteStartArray("files");
                    for (var i = 0; i < redist.Length; i++) WriteFiles(w, redist[i], i);
                    w.WriteEndArray();
                    w.WriteEndObject();
                }
                if (uninstallerImage is not null)
                {
                    w.WriteStartObject("uninstallerImage");
                    w.WriteString("header", Convert.ToBase64String(uninstallerImage.Header));
                    w.WriteString("certificates", Convert.ToBase64String(uninstallerImage.Certificates));
                    w.WriteNumber("checksum", uninstallerImage.Checksum);
                    w.WriteString("sha256", PackageFormat.Hex(uninstallerImage.Sha256));
                    w.WriteEndObject();
                }
                if (testHooks) w.WriteBoolean("testHooks", true);
                w.WriteEndObject();
            }
            return ms.ToArray();
        }

        private static void WriteLocalized(Utf8JsonWriter w, string name, Dictionary<string, string> text)
        {
            w.WriteStartObject(name);
            foreach (var (lang, s) in text) w.WriteString(lang, s);
            w.WriteEndObject();
        }

        /// <summary>ui.licenseList with the file texts embedded; headings, roles, credits and the note stay per-language objects
        /// and are left out when empty.</summary>
        private static void WriteLicenseList(Utf8JsonWriter w, LicenseListSettings list, string[] texts)
        {
            void Optional(string name, Dictionary<string, string> text)
            {
                if (text.Count > 0) WriteLocalized(w, name, text);
            }

            w.WriteStartObject("licenseList");
            w.WriteStartArray("groups");
            var at = 0;
            foreach (var group in list.Groups)
            {
                w.WriteStartObject();
                Optional("title", group.Title);
                w.WriteStartArray("items");
                foreach (var item in group.Items)
                {
                    w.WriteStartObject();
                    w.WriteString("name", item.Name);
                    Optional("role", item.Role);
                    w.WriteString("license", item.License);
                    Optional("credit", item.Credit);
                    w.WriteString("text", texts[at++]);
                    w.WriteEndObject();
                }
                w.WriteEndArray();
                w.WriteEndObject();
            }
            w.WriteEndArray();
            if (list.Note is { } note && (note.Title.Count > 0 || note.Text.Count > 0))
            {
                w.WriteStartObject("note");
                WriteLocalized(w, "title", note.Title);
                WriteLocalized(w, "text", note.Text);
                w.WriteEndObject();
            }
            w.WriteEndObject();
        }

        private static void WriteStrings(Utf8JsonWriter w, string name, IEnumerable<string> values)
        {
            w.WriteStartArray(name);
            foreach (var v in values) w.WriteStringValue(v);
            w.WriteEndArray();
        }

        private static void WriteSource(Utf8JsonWriter w, PrerequisiteSource? s, OfficialInstaller? official = null, string? bundledFile = null)
        {
            if (s is null) return;
            if (!string.IsNullOrEmpty(s.Installer)) w.WriteString("installer", s.Installer.Replace('/', '\\'));
            if (bundledFile is not null) w.WriteString("bundled", bundledFile);
            // Official installers run with their own silent switches unless the project says otherwise.
            WriteStrings(w, "args", s.Arguments.Count == 0 && official is not null && s.Auto.Length > 0 ? official.Arguments : s.Arguments);
            if (s.Download is { Url.Length: > 0 } dl)
            {
                w.WriteStartObject("download");
                w.WriteString("url", dl.Url);
                if (dl.Sha256.Length > 0) w.WriteString("sha256", dl.Sha256.ToLowerInvariant());
                w.WriteNumber("size", dl.Size);
                if (dl.Signer.Length > 0) w.WriteString("signer", dl.Signer);
                w.WriteEndObject();
            }
            else if (s.Auto == "download" && official is not null)
            {
                // Microsoft's link always serves the current installer: pinned by its signature instead of a hash.
                w.WriteStartObject("download");
                w.WriteString("url", official.Url);
                w.WriteNumber("size", 0);
                w.WriteString("signer", official.Signer);
                w.WriteEndObject();
            }
            if (!string.IsNullOrEmpty(s.HelpUrl)) w.WriteString("helpUrl", s.HelpUrl);
            w.WriteString("onFailure", s.OnFailure);
        }

        private static void WriteExtensions(Utf8JsonWriter w, SetupProject p, Localization.Texts texts, IReadOnlyList<VariantSettings> variants, string arch,
                                            IReadOnlyDictionary<PrerequisiteSource, string> bundled)
        {
            var sourceInfo = new Dictionary<PrerequisiteSource, (PrerequisiteSource Source, string Field, PrerequisiteKind Kind, string Version, string Runtime, string VcArchitecture)>(ReferenceEqualityComparer.Instance);
            foreach (var x in OfficialInstallers.Sources(p)) sourceInfo[x.Source] = x;
            void WriteSourceOf(PrerequisiteSource? s)
            {
                if (s is null) return;
                OfficialInstaller? official = null;
                if (sourceInfo.TryGetValue(s, out var info) && s.Auto.Length > 0)
                    official = OfficialInstallers.For(info.Kind, arch, info.Version, info.Runtime, info.VcArchitecture);
                WriteSource(w, s, official, bundled.TryGetValue(s, out var file) ? file : null);
            }
            // A requirement limited to variants that are not in this package is dropped; with a single variant the
            // filter is resolved here (the package then has no variants).
            bool Applies(PrerequisiteSource? s) => s is null || s.Variants.Count == 0 || variants.Count == 0 || s.Variants.Any(id => variants.Any(v => v.Id == id));
            void WriteVariantFilter(PrerequisiteSource? s)
            {
                if (s is null || s.Variants.Count == 0 || variants.Count < 2) return;
                WriteStrings(w, "variants", s.Variants.Where(id => variants.Any(v => v.Id == id)));
            }
            w.WriteStartArray("requirements");
            if (ExtensionValidator.NetFrameworkRelease(p.Requirements.NetFramework) is { } release && Applies(p.Requirements.NetFrameworkSetup))
            {
                w.WriteStartObject();
                w.WriteString("type", "netfx");
                w.WriteNumber("minRelease", release);
                w.WriteString("name", $".NET Framework {p.Requirements.NetFramework}");
                WriteSourceOf(p.Requirements.NetFrameworkSetup);
                WriteVariantFilter(p.Requirements.NetFrameworkSetup);
                w.WriteEndObject();
            }
            if (p.Requirements.WebView2.Required && Applies(p.Requirements.WebView2))
            {
                w.WriteStartObject();
                w.WriteString("type", "webview2");
                w.WriteString("name", "Microsoft Edge WebView2 Runtime");
                if (!string.IsNullOrEmpty(p.Requirements.WebView2.MinVersion)) w.WriteString("minVersion", p.Requirements.WebView2.MinVersion);
                WriteSourceOf(p.Requirements.WebView2);
                WriteVariantFilter(p.Requirements.WebView2);
                w.WriteEndObject();
            }
            if (p.Requirements.WindowsAppRuntime is { Required: true } war && Applies(war))
            {
                var parts = war.Version.Split('-')[0].Split('.');
                var channel = parts[0] == "1" && parts.Length > 1 ? $"{parts[0]}.{parts[1]}" : parts[0];
                w.WriteStartObject();
                w.WriteString("type", "windowsAppRuntime");
                w.WriteString("channel", channel);
                w.WriteString("name", $"Windows App Runtime {war.Version}");
                if (parts[0] != "1") w.WriteString("minVersion", war.Version);  // 2.x+: the package version is the SDK version
                WriteSourceOf(war);
                WriteVariantFilter(war);
                w.WriteEndObject();
            }
            foreach (var r in p.Requirements.DotNet.Where(Applies))
            {
                var (runtime, label) = ExtensionValidator.DotNetRuntime(r.Runtime);
                w.WriteStartObject();
                w.WriteString("type", "dotnet");
                w.WriteString("runtime", runtime);
                w.WriteString("name", $"{label} {r.Version}");
                w.WriteString("minVersion", r.Version);
                w.WriteString("rollForward", r.RollForward);
                WriteSourceOf(r);
                WriteVariantFilter(r);
                w.WriteEndObject();
            }
            if (p.Requirements.VcRedist is { Required: true } vc && Applies(vc))
            {
                var vcArch = vc.Architecture.Length > 0 ? vc.Architecture : arch;
                w.WriteStartObject();
                w.WriteString("type", "vcredist");
                w.WriteString("architecture", vcArch);
                w.WriteString("name", $"Microsoft Visual C++ Redistributable ({vcArch})");
                if (vc.MinVersion.Length > 0) w.WriteString("minVersion", vc.MinVersion);
                WriteSourceOf(vc);
                WriteVariantFilter(vc);
                w.WriteEndObject();
            }
            foreach (var c in p.Requirements.Custom.Where(Applies))
            {
                w.WriteStartObject();
                w.WriteString("type", "custom");
                w.WriteString("id", c.Id);
                w.WriteString("name", c.Name);
                w.WriteStartObject("detect");
                if (c.Detect.Registry is { } reg)
                {
                    w.WriteStartObject("registry");
                    w.WriteString("hive", reg.Hive);
                    w.WriteString("key", reg.Key);
                    w.WriteString("value", reg.Value);
                    w.WriteString("version", reg.Version);
                    w.WriteEndObject();
                }
                else if (c.Detect.File is { } file)
                {
                    w.WriteStartObject("file");
                    w.WriteString("path", file.Path);
                    if (file.Version.Length > 0) w.WriteString("version", file.Version);
                    w.WriteEndObject();
                }
                w.WriteEndObject();
                WriteSource(w, c);
                WriteVariantFilter(c);
                w.WriteEndObject();
            }
            w.WriteEndArray();

            w.WriteStartArray("options");
            foreach (var o in p.Options)
            {
                w.WriteStartObject();
                w.WriteString("id", o.Id);
                WriteLocalized(w, "label", texts.OptionLabels.GetValueOrDefault(o.Id) ?? o.Label);
                w.WriteBoolean("default", o.Default || o.Required);
                if (o.Required) w.WriteBoolean("required", true);
                if (o.QuietDefault is { } qd && !o.Required) w.WriteBoolean("quietDefault", qd);
                if (o.Detect is { } det && (det.RunValue.Length > 0 || det.ScheduledTask.Length > 0))
                {
                    w.WriteStartObject("detect");
                    if (det.RunValue.Length > 0) w.WriteString("runValue", det.RunValue);
                    if (det.ScheduledTask.Length > 0) w.WriteString("scheduledTask", det.ScheduledTask);
                    w.WriteEndObject();
                }
                if (o.Startup is { Name.Length: > 0 } st)
                {
                    w.WriteStartObject("startup");
                    w.WriteString("name", st.Name);
                    WriteStrings(w, "args", st.Arguments);
                    w.WriteEndObject();
                }
                w.WriteEndObject();
            }
            w.WriteEndArray();

            w.WriteStartArray("actions");
            foreach (var (a, index) in p.Actions.Select((a, i) => (a, i)))
            {
                w.WriteStartObject();
                w.WriteString("when", a.When);
                w.WriteString("run", a.Run.Replace('/', '\\'));
                w.WriteStartArray("args");
                foreach (var x in a.Arguments) w.WriteStringValue(x);
                w.WriteEndArray();
                w.WriteNumber("timeoutSeconds", a.TimeoutSeconds);
                w.WriteStartArray("successExitCodes");
                foreach (var code in a.SuccessExitCodes) w.WriteNumberValue(code);
                w.WriteEndArray();
                w.WriteString("onFailure", a.OnFailure);
                if (!string.IsNullOrEmpty(a.IfOption)) w.WriteString("ifOption", a.IfOption);
                if (a.SkipIfInstalled is { } c)
                {
                    w.WriteStartObject("skipIfInstalled");
                    w.WriteString("hive", c.Hive);
                    w.WriteString("key", c.Key);
                    w.WriteString("value", c.Value);
                    w.WriteString("version", c.Version);
                    w.WriteEndObject();
                }
                WriteLocalized(w, "name", texts.ActionNames.GetValueOrDefault(index) ?? a.Name);
                if (a.FallbackArguments is { } fb) WriteStrings(w, "fallbackArgs", fb);
                if (a.FallbackRunValue is { Name.Length: > 0 } rv)
                {
                    w.WriteStartObject("fallbackRunValue");
                    w.WriteString("name", rv.Name);
                    WriteStrings(w, "args", rv.Arguments);
                    w.WriteEndObject();
                }
                w.WriteEndObject();
            }
            w.WriteEndArray();

            w.WriteStartObject("uninstall");
            foreach (var (name, list) in new[] { ("removeData", p.Uninstall.RemoveData), ("removeScheduledTasks", p.Uninstall.RemoveScheduledTasks), ("removeRunValues", p.Uninstall.RemoveRunValues), ("removeShortcuts", p.Uninstall.RemoveShortcuts) })
            {
                w.WriteStartArray(name);
                foreach (var s in list) w.WriteStringValue(s);
                w.WriteEndArray();
            }
            WriteStrings(w, "removeRegistryKeys", p.Uninstall.RemoveRegistryKeys);
            w.WriteStartObject("userData");
            WriteStrings(w, "paths", p.Uninstall.UserData.Paths);
            w.WriteBoolean("default", p.Uninstall.UserData.Default);
            w.WriteEndObject();
            var ec = p.Uninstall.Elevated;
            w.WriteStartObject("elevated");
            WriteStrings(w, "ifExists", ec.IfExists);
            WriteStrings(w, "traceSessions", ec.TraceSessions);
            WriteStrings(w, "scheduledTasks", ec.ScheduledTasks);
            WriteStrings(w, "removeData", ec.RemoveData);
            WriteStrings(w, "removeRegistryKeys", ec.RemoveRegistryKeys);
            w.WriteStartArray("serviceAccess");
            foreach (var s in ec.ServiceAccess)
            {
                w.WriteStartObject();
                w.WriteString("service", s.Service);
                WriteStrings(w, "rights", s.Rights);
                w.WriteEndObject();
            }
            w.WriteEndArray();
            w.WriteEndObject();
            w.WriteEndObject();

            // Built-in updates (uninstall.exe /check-update, /install-update); the uninstaller keeps this header.
            var u = p.Update;
            if (u.Enabled)
            {
                w.WriteStartObject("update");
                if (!string.IsNullOrWhiteSpace(u.GitHub))
                {
                    w.WriteString("github", u.GitHub.Trim());
                    w.WriteString("asset", ProjectValidator.UpdateAssetTemplate(p));
                    w.WriteBoolean("prerelease", u.Prerelease);
                    if (u.Checksums.Length > 0) w.WriteString("checksums", u.Checksums);
                }
                else
                {
                    w.WriteString("feed", u.Feed.Trim());
                }
                if (u.Signer.Length > 0) w.WriteString("signer", u.Signer);
                if (u.Differential) w.WriteBoolean("differential", true);
                if (u.Channel is { Length: > 0 } channel && channel != UpdateFeed.StableChannel) w.WriteString("channel", channel);
                w.WriteEndObject();
            }
        }

        private static void WriteStreams(Utf8JsonWriter w, List<StreamRecord> streams)
        {
            w.WriteStartArray("streams");
            foreach (var s in streams)
            {
                w.WriteStartObject();
                w.WriteNumber("offset", s.Offset);
                w.WriteNumber("size", s.Size);
                w.WriteNumber("rawSize", s.RawSize);
                w.WriteString("sha256", PackageFormat.Hex(s.Sha256));
                w.WriteEndObject();
            }
            w.WriteEndArray();
        }

        private static void WriteFiles(Utf8JsonWriter w, CompressedStream s, int streamIndex)
        {
            foreach (var f in s.Files)
            {
                w.WriteStartObject();
                w.WriteString("path", f.File.RelativePath);
                w.WriteNumber("size", f.File.Size);
                w.WriteString("sha256", PackageFormat.Hex(f.Sha256));
                w.WriteNumber("stream", streamIndex);
                w.WriteNumber("offset", f.Offset);
                if (f.File.Attributes != 0) w.WriteNumber("attributes", (int)f.File.Attributes);
                if (f.File.Preserve) w.WriteBoolean("preserve", true);
                if (f.File.Variant.Length > 0) w.WriteString("variant", f.File.Variant);
                if (BranchFilterState.HeaderName(f.Filter) is { } filterName) w.WriteString("filter", filterName);
                w.WriteEndObject();
            }
        }
    }
}
