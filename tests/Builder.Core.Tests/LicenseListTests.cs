using System.Text;
using FluentSetup.Builder.Core.Model;
using FluentSetup.Builder.Core.Packaging;
using FluentSetup.Builder.Core.Validation;
using Xunit;

namespace FluentSetup.Builder.Core.Tests;

/// <summary>ui.licenseList: validation, the texts read for the header, the header itself, round trip and Rebase.</summary>
public class LicenseListTests
{
    private static SetupProject Valid(TempDir dir)
    {
        dir.File("app/App.exe");
        dir.File("mit.txt", "MIT License\n\nPermission is hereby granted.");
        return new SetupProject
        {
            App = new AppInfo { Id = "Test.App", Name = "Test", Publisher = "Me", Version = "1.2.3", MainExecutable = "App.exe" },
            Files = new FileSettings { Source = "app" },
            Ui = new UiSettings { LicenseStyle = "inline", LicenseList = List(Item("zstd", "mit.txt")) },
        };
    }

    private static LicenseItem Item(string name, params string[] files) => new() { Name = name, License = "MIT", Files = [.. files] };

    private static LicenseListSettings List(params LicenseItem[] items) => new() { Groups = [new LicenseGroup { Items = [.. items] }] };

    private static ISet<string> Codes(SetupProject p, TempDir dir, Severity severity) =>
        ProjectValidator.Validate(p, dir.Path).Items.Where(d => d.Severity == severity).Select(d => d.Code).ToHashSet();

    [Fact]
    public void AValidListPasses()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.LicenseList!.Groups[0].Title = new() { ["en-US"] = "Open source", ["*"] = "Open source" };
        p.Ui.LicenseList.Groups[0].Items[0].Role = new() { ["ru-RU"] = "сжатие" };
        p.Ui.LicenseList.Note = new LicenseNote { Title = new() { ["en-US"] = "Note" }, Text = new() { ["en-US"] = "Text" } };
        Assert.Empty(Codes(p, dir, Severity.Error));
        Assert.DoesNotContain("FS1319", Codes(p, dir, Severity.Warning));
    }

    [Fact]
    public void ListWithoutInlineStyleIsAWarning()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.LicenseStyle = "page";
        Assert.Contains("FS1319", Codes(p, dir, Severity.Warning));
        Assert.DoesNotContain("FS1319", Codes(p, dir, Severity.Error));
    }

    [Theory]
    [InlineData("page", true, false)]
    [InlineData("inline", false, false)]
    [InlineData("step", false, false)]
    [InlineData("tabs", true, true)]
    public void TheLicenseStyleIsCheckedAndTheListNeedsInlineOrStep(string style, bool listWarning, bool styleError)
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.LicenseStyle = style;
        Assert.Equal(listWarning, Codes(p, dir, Severity.Warning).Contains("FS1319"));
        Assert.Equal(styleError, Codes(p, dir, Severity.Error).Contains("FS1315"));
        Assert.Equal(!styleError, Codes(p, dir, Severity.Error).Count == 0);
    }

    [Fact]
    public void EmptyGroupsAndItemsAreReported()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.LicenseList = new LicenseListSettings();
        Assert.Contains("FS1329", Codes(p, dir, Severity.Error));
        p.Ui.LicenseList = new LicenseListSettings { Groups = [new LicenseGroup()] };
        Assert.Contains("FS1329", Codes(p, dir, Severity.Error));
    }

    [Fact]
    public void ARowNeedsANameALicenseAndFiles()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.LicenseList = List(new LicenseItem { Name = " ", License = "" });
        var errors = Codes(p, dir, Severity.Error);
        Assert.Contains("FS1330", errors);
        Assert.Contains("FS1331", errors);
        // Name and license are two problems of the same code: both are reported.
        Assert.Equal(2, ProjectValidator.Validate(p, dir.Path).Items.Count(d => d.Code == "FS1330"));
    }

    [Fact]
    public void MissingAndTooLargeFilesAreReported()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        dir.File("big.txt", new string('x', 1024 * 1024 + 1));
        p.Ui.LicenseList = List(Item("a", "nope.txt"), Item("b", "big.txt"));
        var errors = Codes(p, dir, Severity.Error);
        Assert.Contains("FS1332", errors);
        Assert.Contains("FS1333", errors);
        Assert.DoesNotContain("FS1334", errors);
    }

    [Fact]
    public void TheListAsAWholeIsLimited()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        // Five files just under the per-file limit add up to more than 4 MB.
        var items = Enumerable.Range(0, 5).Select(i => Item("c" + i, dir.File($"t{i}.txt", new string('x', 1024 * 1024 - 10)))).ToArray();
        p.Ui.LicenseList = List(items);
        var errors = Codes(p, dir, Severity.Error);
        Assert.Contains("FS1334", errors);
        Assert.DoesNotContain("FS1333", errors);
    }

    [Fact]
    public void ATextKeyThatIsNotALanguageTagIsAWarning()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.LicenseList!.Groups[0].Title = new() { ["english"] = "Open source" };
        p.Ui.LicenseList.Groups[0].Items[0].Credit = new() { ["*"] = "fine", ["de-DE"] = "fine" };
        Assert.Contains("FS1335", Codes(p, dir, Severity.Warning));
        Assert.Empty(Codes(p, dir, Severity.Error));
    }

    [Fact]
    public void TextsAreReadAsUtf8WithLfAndNoBom()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        File.WriteAllBytes(Path.Combine(dir.Path, "bom.txt"), [.. new UTF8Encoding(true).GetPreamble(), .. Encoding.UTF8.GetBytes("Zeile 1\r\nZeile \u00fc\r\n\r\n")]);
        dir.File("a.txt", "A\r\n");
        dir.File("b.txt", "B\n\n");
        p.Ui.LicenseList = new LicenseListSettings
        {
            Groups = [new LicenseGroup { Items = [Item("one", "bom.txt"), Item("two", "a.txt", "b.txt")] }, new LicenseGroup { Items = [Item("three", "mit.txt")] }],
        };

        var texts = PackageBuilder.ReadLicenseList(p, dir.Path)!;

        Assert.Equal(3, texts.Length);
        Assert.Equal("Zeile 1\nZeile \u00fc", texts[0]);  // BOM and CR LF gone, trailing blank lines trimmed
        Assert.Equal("--- a.txt ---\n\nA\n\n--- b.txt ---\n\nB", texts[1]);  // several files: a separator line with each name
        Assert.StartsWith("MIT License\n\n", texts[2]);
    }

    [Fact]
    public void NoListMeansNoTexts()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.LicenseList = null;
        Assert.Null(PackageBuilder.ReadLicenseList(p, dir.Path));
    }

    [Fact]
    public void ProjectRoundTripsTheList()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        var item = p.Ui.LicenseList!.Groups[0].Items[0];
        item.Role = new() { ["en-US"] = "compression" };
        item.Credit = new() { ["*"] = "Meta" };
        p.Ui.LicenseList.Groups[0].Title = new() { ["en-US"] = "Components" };
        p.Ui.LicenseList.Note = new LicenseNote { Title = new() { ["en-US"] = "Thanks" }, Text = new() { ["en-US"] = "To all." } };
        var path = Path.Combine(dir.Path, "fluentsetup.json");
        ProjectSerializer.Save(p, path);

        var back = ProjectSerializer.Load(path).Ui.LicenseList!;

        var row = Assert.Single(Assert.Single(back.Groups).Items);
        Assert.Equal("zstd", row.Name);
        Assert.Equal("MIT", row.License);
        Assert.Equal("compression", row.Role["en-US"]);
        Assert.Equal("Meta", row.Credit["*"]);
        Assert.Equal("mit.txt", Assert.Single(row.Files));
        Assert.Equal("Components", back.Groups[0].Title["en-US"]);
        Assert.Equal("To all.", back.Note!.Text["en-US"]);
        Assert.Null(ProjectSerializer.Load(WriteWithoutList(dir)).Ui.LicenseList);
    }

    private static string WriteWithoutList(TempDir dir)
    {
        var p = Valid(dir);
        p.Ui.LicenseList = null;
        var path = Path.Combine(dir.Path, "plain.json");
        ProjectSerializer.Save(p, path);
        return path;
    }

    [Fact]
    public void RebaseMovesTheListFiles()
    {
        var root = OperatingSystem.IsWindows() ? @"C:\work" : "/work";
        var p = new SetupProject();
        p.Ui.LicenseList = List(Item("a", "licenses/a.txt", "b.txt"));

        var changed = ProjectPaths.Rebase(p, Path.Combine(root, "app"), Path.Combine(root, "app", "new"));

        var files = p.Ui.LicenseList.Groups[0].Items[0].Files;
        Assert.Equal("../licenses/a.txt", files[0]);
        Assert.Equal($"..{Path.DirectorySeparatorChar}b.txt", files[1]);
        Assert.Contains("ui.licenseList.groups[0].items[0].files[0]", changed);
    }

    private static string RuntimeRoot => Path.Combine(AppContext.BaseDirectory, "runtime");

    [Fact]
    public async Task TheHeaderCarriesTheListWithItsTexts()
    {
        Assert.True(File.Exists(Path.Combine(RuntimeRoot, "x64", "FluentSetup.Stub.exe")), "installer runtime missing - build the native projects first");
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.License = "mit.txt";
        p.Output = new OutputSettings { Directory = "out", Compression = "fast" };
        var list = p.Ui.LicenseList!;
        list.Groups[0].Title = new() { ["en-US"] = "Components" };
        list.Groups[0].Items[0].Role = new() { ["en-US"] = "compression", ["ru-RU"] = "сжатие" };
        list.Note = new LicenseNote { Title = new() { ["en-US"] = "Note" }, Text = new() { ["en-US"] = "Body" } };
        var path = Path.Combine(dir.Path, "fluentsetup.json");
        ProjectSerializer.Save(p, path);

        var report = await new PackageBuilder().BuildAsync(p, path, new BuildOptions { RuntimeRoot = RuntimeRoot });
        Assert.True(report.Success, report.Error);

        var info = PackageInspector.Inspect(report.OutputPath!, verifyStreams: false);
        Assert.Empty(info.Problems);
        var ui = info.Header!.RootElement.GetProperty("ui");
        var groups = ui.GetProperty("licenseList").GetProperty("groups");
        var row = groups[0].GetProperty("items")[0];
        Assert.Equal("Components", groups[0].GetProperty("title").GetProperty("en-US").GetString());
        Assert.Equal("zstd", row.GetProperty("name").GetString());
        Assert.Equal("MIT", row.GetProperty("license").GetString());
        Assert.Equal("сжатие", row.GetProperty("role").GetProperty("ru-RU").GetString());
        Assert.False(row.TryGetProperty("credit", out _));  // empty fields are left out
        Assert.StartsWith("MIT License\n\nPermission", row.GetProperty("text").GetString());
        Assert.Equal("Body", ui.GetProperty("licenseList").GetProperty("note").GetProperty("text").GetProperty("en-US").GetString());

        // The step style writes the style and the list as well.
        p.Ui.LicenseStyle = "step";
        ProjectSerializer.Save(p, path);
        var step = await new PackageBuilder().BuildAsync(p, path, new BuildOptions { RuntimeRoot = RuntimeRoot });
        Assert.True(step.Success, step.Error);
        var stepUi = PackageInspector.Inspect(step.OutputPath!, verifyStreams: false).Header!.RootElement.GetProperty("ui");
        Assert.Equal("step", stepUi.GetProperty("licenseStyle").GetString());
        Assert.Equal("zstd", stepUi.GetProperty("licenseList").GetProperty("groups")[0].GetProperty("items")[0].GetProperty("name").GetString());

        // The same project with the page style writes no list at all.
        p.Ui.LicenseStyle = "page";
        ProjectSerializer.Save(p, path);
        var page = await new PackageBuilder().BuildAsync(p, path, new BuildOptions { RuntimeRoot = RuntimeRoot });
        Assert.True(page.Success, page.Error);
        Assert.False(PackageInspector.Inspect(page.OutputPath!, verifyStreams: false).Header!.RootElement.GetProperty("ui").TryGetProperty("licenseList", out _));
    }
}
