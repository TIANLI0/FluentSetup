using System.Text.Json;
using FluentSetup.Builder.Core.Model;
using FluentSetup.Builder.Core.Packaging;
using FluentSetup.Builder.Core.Validation;
using Xunit;

namespace FluentSetup.Builder.Core.Tests;

/// <summary>ui.languages and ui.languagePicker: validation (FS1316-FS1318), defaults, project file and package header.</summary>
public class LanguagesTests
{
    private static SetupProject Valid(TempDir dir)
    {
        dir.File("app/App.exe");
        return new SetupProject
        {
            App = new AppInfo { Id = "Test.App", Name = "Test", Publisher = "Me", Version = "1.2.3", MainExecutable = "App.exe" },
            Files = new FileSettings { Source = "app" },
        };
    }

    private static List<Diagnostic> Items(SetupProject p, TempDir dir) => [.. ProjectValidator.Validate(p, dir.Path).Items];

    private static List<Diagnostic> Errors(SetupProject p, TempDir dir) => [.. Items(p, dir).Where(d => d.Severity == Severity.Error)];

    [Fact]
    public void DefaultsKeepEveryLanguageAndShowThePicker()
    {
        var ui = new UiSettings();
        Assert.Empty(ui.Languages);
        Assert.True(ui.LanguagePicker);
    }

    [Fact]
    public void BuiltInLanguagesPass()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.Languages = ["en-US", "ru-RU", "zh-TW", "de-DE"];
        p.Ui.DefaultLanguage = "ru-RU";
        Assert.DoesNotContain(Items(p, dir), d => d.Code is "FS1316" or "FS1317" or "FS1318");
    }

    [Fact]
    public void AnEmptyListIsNotChecked()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.DefaultLanguage = "ja-JP";
        Assert.DoesNotContain(Items(p, dir), d => d.Code is "FS1316" or "FS1317" or "FS1318");
    }

    [Theory]
    [InlineData("english")]
    [InlineData("e")]
    [InlineData("en US")]
    [InlineData("")]
    [InlineData("en-")]
    public void NotATagIsAnError(string tag)
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.Languages = ["en-US", tag];
        var error = Assert.Single(Errors(p, dir), d => d.Code == "FS1316");
        Assert.Equal("ui.languages[1]", error.Field);
    }

    [Fact]
    public void ALanguageTheInstallerDoesNotShipNeedsPackageStrings()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.Languages = ["en-US", "nl-NL"];
        var error = Assert.Single(Errors(p, dir), d => d.Code == "FS1316");
        Assert.Equal("ui.languages[1]", error.Field);
        Assert.Contains("nl-NL", error.Message, StringComparison.Ordinal);

        p.Ui.Strings["nl-NL"] = new Dictionary<string, string> { ["button.install"] = "Installeren" };
        Assert.DoesNotContain(Errors(p, dir), d => d.Code == "FS1316");
    }

    [Fact]
    public void ADuplicateIsAnErrorWhateverTheCase()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.Languages = ["ru-RU", "en-US", "RU-ru"];
        var error = Assert.Single(Errors(p, dir), d => d.Code == "FS1317");
        Assert.Equal("ui.languages[2]", error.Field);
        Assert.DoesNotContain(Errors(p, dir), d => d.Code == "FS1316");
    }

    [Fact]
    public void ADefaultLanguageOutsideTheListIsOnlyAWarning()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.Languages = ["en-US", "de-DE"];
        p.Ui.DefaultLanguage = "ja-JP";
        var warning = Assert.Single(Items(p, dir), d => d.Code == "FS1318");
        Assert.Equal(Severity.Warning, warning.Severity);
        Assert.Equal("ui.defaultLanguage", warning.Field);
        Assert.Empty(Errors(p, dir));

        p.Ui.DefaultLanguage = "DE-de";
        Assert.DoesNotContain(Items(p, dir), d => d.Code == "FS1318");
        p.Ui.DefaultLanguage = "auto";
        Assert.DoesNotContain(Items(p, dir), d => d.Code == "FS1318");
    }

    [Fact]
    public void MessagesHaveTemplatesForTheBuilderTranslations()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.Languages = ["en-US", "nope!", "nl-NL", "en-US"];
        p.Ui.DefaultLanguage = "ja-JP";
        var all = Items(p, dir).Where(d => d.Code is "FS1316" or "FS1317" or "FS1318").ToList();
        Assert.Equal(["FS1316", "FS1316", "FS1317", "FS1318"], all.Select(d => d.Code).OrderBy(c => c, StringComparer.Ordinal));
        Assert.All(all, d => Assert.NotNull(d.Template));
    }

    [Fact]
    public void ProjectRoundTripsTheLanguages()
    {
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Ui.Languages = ["en-US", "ru-RU"];
        p.Ui.LanguagePicker = false;
        var path = Path.Combine(dir.Path, "fluentsetup.json");
        ProjectSerializer.Save(p, path);

        using (var json = JsonDocument.Parse(File.ReadAllText(path)))
        {
            var ui = json.RootElement.GetProperty("ui");
            Assert.Equal(["en-US", "ru-RU"], ui.GetProperty("languages").EnumerateArray().Select(e => e.GetString()));
            Assert.False(ui.GetProperty("languagePicker").GetBoolean());
        }

        var back = ProjectSerializer.Load(path);
        Assert.Equal(["en-US", "ru-RU"], back.Ui.Languages);
        Assert.False(back.Ui.LanguagePicker);
    }

    [Fact]
    public void ProjectsWithoutThemLoadWithTheDefaults()
    {
        var p = ProjectSerializer.Parse("""{ "schemaVersion": 1, "app": { "id": "Test.App", "name": "T", "version": "1.0.0" }, "ui": { "defaultLanguage": "ru-RU" } }""");
        Assert.Empty(p.Ui.Languages);
        Assert.True(p.Ui.LanguagePicker);
        Assert.Equal("ru-RU", p.Ui.DefaultLanguage);

        var explicitNull = ProjectSerializer.Parse("""{ "schemaVersion": 1, "app": { "id": "Test.App", "name": "T", "version": "1.0.0" }, "ui": { "languages": null } }""");
        Assert.Empty(explicitNull.Ui.Languages);
    }

    [Fact]
    public async Task PackageHeaderCarriesTheLanguages()
    {
        var runtime = Path.Combine(AppContext.BaseDirectory, "runtime");
        Assert.True(File.Exists(Path.Combine(runtime, "x64", "FluentSetup.Stub.exe")), "installer runtime missing - build the native projects first");
        using var dir = new TempDir();
        var p = Valid(dir);
        p.Output = new OutputSettings { Directory = "out", Compression = "fast" };
        p.Ui.Languages = ["ru-RU", "en-US"];
        p.Ui.LanguagePicker = false;
        var path = Path.Combine(dir.Path, "fluentsetup.json");
        ProjectSerializer.Save(p, path);
        var report = await new PackageBuilder().BuildAsync(p, path, new BuildOptions { RuntimeRoot = runtime });
        Assert.True(report.Success, report.Error);

        var info = PackageInspector.Inspect(report.OutputPath!, verifyStreams: false);
        var ui = info.Header!.RootElement.GetProperty("ui");
        Assert.Equal(["ru-RU", "en-US"], ui.GetProperty("languages").EnumerateArray().Select(e => e.GetString()));
        Assert.False(ui.GetProperty("languagePicker").GetBoolean());
    }
}
