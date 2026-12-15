#include "pch.h"

#include "MainWindow.xaml.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include "App.xaml.h"
#include "Common/text.h"
#include "IPC/protocol.h"
#include "Strings.h"
#include "UiChannel.h"

#include <algorithm>
#include <limits>

using namespace winrt;
using namespace winrt::Microsoft::UI;
using namespace winrt::Microsoft::UI::Windowing;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;
using fsetup::json::Value;
using fsui::Fmt;
using fsui::Str;

namespace fsui {
extern std::wstring g_simulate;
}

namespace winrt::FluentSetupUI::implementation {

namespace {

constexpr int kWindowWidth = 720;   // DIP
constexpr int kWindowHeight = 540;  // DIP

const Value& Hello() { return fsui::UiChannel::Get().hello(); }

// What a hello needs controls for: the choices, variants and inputs (ids, types, lists of choices). Two languages of
// one package give the same shape, so a language switch can change the texts of the controls in place.
std::string ControlShape(const Value& hello) {
    std::string shape;
    for (const auto& c : hello["options"]["choices"].array()) shape += "c:" + c["id"].asString() + (c["required"].asBool() ? "!;" : ";");
    for (const auto& v : hello["variants"].array()) shape += "v:" + v["id"].asString() + ";";
    for (const auto& i : hello["inputs"].array()) {
        shape += "i:" + i["id"].asString() + "/" + i["type"].asString() + (i["description"].asString().empty() ? "" : "/d") + "[";
        for (const auto& choice : i["choices"].array()) shape += choice["value"].asString() + ",";
        shape += "];";
    }
    for (const auto& l : hello["links"].array()) shape += "l:" + l["url"].asString() + "|" + l["icon"].asString() + ";";
    return shape;
}

std::wstring VariantCaption(const Value& variant) {
    return variant["label"].asWide() + L" (" + fsetup::FormatBytes(variant["requiredBytes"].asUint()) + L")";
}

void SetVisible(UIElement const& e, bool visible) { e.Visibility(visible ? Visibility::Visible : Visibility::Collapsed); }

void SetLine(TextBlock const& t, const std::wstring& text) {
    t.Text(text);
    SetVisible(t, !text.empty());
}

Brush ThemeBrush(const wchar_t* key) { return Application::Current().Resources().Lookup(box_value(key)).as<Brush>(); }
Style ThemeStyle(const wchar_t* key) { return Application::Current().Resources().Lookup(box_value(key)).as<Style>(); }

[[noreturn]] void SimulatedCrash() {
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(0xC0000005));
    for (;;) ::Sleep(INFINITE);
}

}  // namespace

winrt::fire_and_forget MainWindow::LoadBanner(std::wstring path, int maxPixels) {
    using namespace winrt::Windows::Graphics::Imaging;
    auto weak = get_weak();
    try {
        auto stream = co_await winrt::Windows::Storage::Streams::FileRandomAccessStream::OpenAsync(
            path, winrt::Windows::Storage::FileAccessMode::Read);
        auto decoder = co_await BitmapDecoder::CreateAsync(stream);
        auto frame = co_await decoder.GetFrameAsync(0);
        BitmapTransform transform;
        const uint32_t width = frame.PixelWidth(), height = frame.PixelHeight();
        if (width == 0 || height == 0) co_return;
        if (width > static_cast<uint32_t>(maxPixels)) {  // never upscaled; the Image scales down to the page width
            transform.ScaledWidth(static_cast<uint32_t>(maxPixels));
            transform.ScaledHeight(std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(height) * maxPixels / width)));
            transform.InterpolationMode(BitmapInterpolationMode::Fant);
        }
        auto bitmap = co_await frame.GetSoftwareBitmapAsync(BitmapPixelFormat::Bgra8, BitmapAlphaMode::Premultiplied, transform,
                                                            ExifOrientationMode::RespectExifOrientation,
                                                            ColorManagementMode::DoNotColorManage);
        Imaging::SoftwareBitmapSource source;
        co_await source.SetBitmapAsync(bitmap);
        if (auto self = weak.get()) {
            self->BannerImage().Source(source);
            SetVisible(self->BannerImage(), self->page_ == Page::Welcome);
        }
    } catch (...) {
        // The banner is decorative: an unreadable one is simply not shown.
    }
}

winrt::fire_and_forget MainWindow::LoadIconFrame(std::wstring path, int pixels, std::function<void(ImageSource const&)> apply) {
    using namespace winrt::Windows::Graphics::Imaging;
    try {
        auto stream = co_await winrt::Windows::Storage::Streams::FileRandomAccessStream::OpenAsync(
            path, winrt::Windows::Storage::FileAccessMode::Read);
        auto decoder = co_await BitmapDecoder::CreateAsync(stream);
        // Smallest frame that is at least as large as needed; otherwise the largest one.
        uint32_t best = 0, bestWidth = 0;
        bool bestBigEnough = false;
        for (uint32_t i = 0; i < decoder.FrameCount(); ++i) {
            auto frame = co_await decoder.GetFrameAsync(i);
            const uint32_t w = frame.PixelWidth();
            const bool bigEnough = w >= static_cast<uint32_t>(pixels);
            if ((bigEnough && (!bestBigEnough || w < bestWidth)) || (!bigEnough && !bestBigEnough && w > bestWidth)) {
                best = i;
                bestWidth = w;
                bestBigEnough = bigEnough;
            }
        }
        auto frame = co_await decoder.GetFrameAsync(best);
        BitmapTransform transform;
        if (frame.PixelWidth() != static_cast<uint32_t>(pixels)) {
            transform.ScaledWidth(static_cast<uint32_t>(pixels));
            transform.ScaledHeight(static_cast<uint32_t>(pixels) * frame.PixelHeight() / std::max<uint32_t>(frame.PixelWidth(), 1));
            transform.InterpolationMode(BitmapInterpolationMode::Fant);
        }
        auto bitmap = co_await frame.GetSoftwareBitmapAsync(BitmapPixelFormat::Bgra8, BitmapAlphaMode::Premultiplied, transform,
                                                            ExifOrientationMode::IgnoreExifOrientation,
                                                            ColorManagementMode::DoNotColorManage);
        Imaging::SoftwareBitmapSource source;  // the continuation is back on the UI thread (C++/WinRT apartment resume)
        co_await source.SetBitmapAsync(bitmap);
        apply(source);
    } catch (...) {
        // An unreadable icon is cosmetic.
    }
}

MainWindow::MainWindow() {
    InitializeComponent();
    dispatcher_ = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    if (fsui::g_simulate == L"crash-before-ready") SimulatedCrash();

    InitWindow();
    ApplyStaticText();
    ApplyHello();
    ShowPage(Page::Welcome);

    RootGrid().Loaded([weak = get_weak()](auto&&, auto&&) {
        auto self = weak.get();
        if (!self) return;
        if (self->PrimaryButton().IsEnabled()) self->PrimaryButton().Focus(FocusState::Programmatic);
        // "ready" = the XAML tree is live and laid out. Only now may the bootstrapper commit to this front end.
        self->dispatcher_.TryEnqueue(Microsoft::UI::Dispatching::DispatcherQueuePriority::Low, [weak] {
            auto self = weak.get();
            if (!self || self->readySent_) return;
            self->readySent_ = true;
            if (fsui::g_simulate == L"hang") return;
            auto& channel = fsui::UiChannel::Get();
            channel.SendType("ready");
            channel.StartReader(
                [weak](Value m) {
                    if (auto s = weak.get()) {
                        s->dispatcher_.TryEnqueue([weak, m = std::move(m)]() mutable {
                            if (auto s2 = weak.get()) s2->HandleMessage(std::move(m));
                        });
                    }
                },
                [weak] {
                    if (auto s = weak.get()) {
                        s->dispatcher_.TryEnqueue([weak] {
                            if (auto s2 = weak.get()) s2->OnPeerLost();
                        });
                    }
                });
            // uninstall.exe /repair: straight to the repair. Passive mode (/passive, Inno /SILENT from an app's
            // updater): no questions, straight to the progress page.
            if (!channel.preview() && Hello()["modify"]["startRepair"].asBool()) self->StartRepair();
            else if (Hello()["passive"].asBool() && !channel.preview()) self->StartInstall();
            else if (!channel.preview() && Hello()["modify"]["canUpdate"].asBool()) channel.SendType("checkUpdate");
        });
    });
}

void MainWindow::InitWindow() {
    if (auto native = this->try_as<::IWindowNative>()) native->get_WindowHandle(&hwnd_);
    ExtendsContentIntoTitleBar(true);
    SetTitleBar(AppTitleBar());

    auto appWindow = AppWindow();
    if (auto presenter = appWindow.Presenter().try_as<OverlappedPresenter>()) {
        presenter.IsMaximizable(false);
        presenter.IsResizable(false);
    }
    const double scale = hwnd_ ? ::GetDpiForWindow(hwnd_) / 96.0 : 1.0;
    const int width = static_cast<int>(kWindowWidth * scale);
    const int height = static_cast<int>(kWindowHeight * scale);
    appWindow.Resize({width, height});
    const auto work = DisplayArea::GetFromWindowId(appWindow.Id(), DisplayAreaFallback::Nearest).WorkArea();
    appWindow.Move({work.X + (work.Width - width) / 2, work.Y + (work.Height - height) / 2});

    const auto& ui = Hello()["ui"];
    const std::string& theme = ui["theme"].asString();
    if (theme == "light") {
        RootGrid().RequestedTheme(ElementTheme::Light);
        appWindow.TitleBar().PreferredTheme(TitleBarTheme::Light);
    } else if (theme == "dark") {
        RootGrid().RequestedTheme(ElementTheme::Dark);
        appWindow.TitleBar().PreferredTheme(TitleBarTheme::Dark);
    } else {
        appWindow.TitleBar().PreferredTheme(TitleBarTheme::UseDefaultAppMode);
    }
    const std::string& backdrop = ui["backdrop"].asString();
    if (backdrop == "none") {
        RootGrid().Background(ThemeBrush(L"SolidBackgroundFillColorBaseBrush"));
    } else {
        MicaBackdrop mica;
        if (backdrop == "micaAlt") mica.Kind(Microsoft::UI::Composition::SystemBackdrops::MicaKind::BaseAlt);
        SystemBackdrop(mica);
    }

    const std::wstring icon = Hello()["app"]["iconPath"].asWide();
    if (!icon.empty() && ::GetFileAttributesW(icon.c_str()) != INVALID_FILE_ATTRIBUTES) {
        appWindow.SetIcon(icon);
        // WIC picks the .ico frame that fits the DPI (BitmapImage would upscale the first, small frame: blurry).
        LoadIconFrame(icon, static_cast<int>(72 * scale), [weak = get_weak()](ImageSource const& src) {
            if (auto self = weak.get()) self->AppIcon().Source(src);
        });
        LoadIconFrame(icon, static_cast<int>(16 * scale), [weak = get_weak()](ImageSource const& src) {
            if (auto self = weak.get()) {
                ImageIconSource iconSource;
                iconSource.ImageSource(src);
                self->AppTitleBar().IconSource(iconSource);
            }
        });
    } else {
        SetVisible(AppIcon(), false);
    }
    const std::wstring banner = ui["bannerPath"].asWide();
    if (!banner.empty() && ::GetFileAttributesW(banner.c_str()) != INVALID_FILE_ATTRIBUTES) {
        LoadBanner(banner, static_cast<int>((kWindowWidth - 64) * scale));
    }
    // Framework strings and CJK glyph selection follow the installer's language.
    const std::wstring language = Hello()["language"].asWide();
    if (!language.empty()) RootGrid().Language(language);

    appWindow.Closing([weak = get_weak()](auto&&, AppWindowClosingEventArgs const& args) {
        auto self = weak.get();
        if (!self || self->closing_) return;
        args.Cancel(true);
        self->RequestClose();
    });
}

std::wstring MainWindow::AppName() const { return Hello()["app"]["name"].asWide(); }
bool MainWindow::IsUninstall() const { return Hello()["mode"].asString() == "uninstall"; }
bool MainWindow::IsModify() const { return Hello()["mode"].asString() == "modify"; }
bool MainWindow::CanRepair() const { return IsModify() && Hello()["modify"]["canRepair"].asBool(); }

void MainWindow::ApplyStaticText() {
    ScopeLabel().Text(Str("options.scope"));
    ScopeUserRadio().Content(box_value(Str("options.scope.userShort")));
    ScopeMachineRadio().Content(box_value(Str("options.scope.machineShort")));
    DesktopCheck().Content(box_value(Str("options.desktop")));
    StartMenuCheck().Content(box_value(Str("options.startMenu")));
    LicenseAccept().Content(box_value(Str("license.accept")));
    LaunchCheck().Content(box_value(Str("launchWhenReady")));
    PublisherLabel().Text(Str("label.publisher"));
    VersionLabel().Text(Str("label.version"));
    LocationLabelDetail().Text(Str("label.location"));
    SizeLabel().Text(Str("label.size"));
    LanguageLabel().Text(Str("label.language"));
    Automation::AutomationProperties::SetName(LanguageCombo(), Str("label.language"));
    ChangeLink().Content(box_value(Str("button.change")));
    Automation::AutomationProperties::SetName(ChangeLink(), Str("options.browseTitle"));
    ViewLogLink().Content(box_value(Str("result.viewLog")));
    OpenFolderLink().Content(box_value(Str("result.openFolder")));
    ResultDetails().Header(box_value(Str("result.details")));
    Automation::AutomationProperties::SetName(LicenseText(), Str("license.title"));
    Automation::AutomationProperties::SetName(ProgressBarControl(), Str("progress.accessibleName"));
    Automation::AutomationProperties::SetName(ScopeRadios(), Str("options.scope"));
    VariantLabel().Text(Str("options.variant"));
    RemoveDataCheck().Content(winrt::box_value(Str("uninstall.removeData")));
    Automation::AutomationProperties::SetName(VariantRadios(), Str("options.variant"));
    InputsHeading().Text(Str("inputs.title"));
    InputsSubtitle().Text(Fmt(IsModify() ? "inputs.subtitle.modify" : "inputs.subtitle", {AppName()}));
    RepairNote().Text(Str("modify.repairBody"));
    UpdateButton().Content(winrt::box_value(Str("modify.updateButton")));
}

// The texts at the top of the first page: window title, description, verified publisher, notice about an existing
// install. Texts only: a language switch runs it again on the live controls.
void MainWindow::ApplyHeaderTexts() {
    const Value& h = Hello();
    const Value& existing = h["existing"];
    const std::wstring name = AppName();

    std::wstring title = h["ui"]["title"].asWide();
    if (title.empty()) title = Fmt(IsUninstall() ? "window.title.uninstall" : IsModify() ? "modify.title" : "window.title.install", {name});
    if (fsui::UiChannel::Get().preview()) title += L" – " + Str("preview.suffix");
    Title(title);
    AppTitleBar().Title(title);

    std::wstring description = h["ui"]["welcomeText"].asWide();
    if (IsUninstall()) description = Fmt("uninstall.body", {name});
    if (IsModify()) description = Fmt("modify.subtitle", {name, h["app"]["version"].asWide()});
    SetLine(DescriptionText(), description);

    // Publisher line, only for a verified signature: who signed the running setup (not the self-declared publisher of
    // the package). Unsigned setups are common and Windows already says so in SmartScreen/UAC: no line, no warning.
    const Value& signature = h["signature"];
    const bool verified = signature["state"].asString() == "valid" && !signature["publisher"].asWide().empty();
    SignatureText().Text(verified ? Fmt("welcome.verifiedPublisher", {signature["publisher"].asWide()}) : L"");
    SignatureIcon().Glyph(L"\xE73E");  // CheckMark
    SignatureIcon().Foreground(ThemeBrush(L"SystemFillColorSuccessBrush"));
    SignatureText().Foreground(ThemeBrush(L"TextFillColorSecondaryBrush"));

    const std::string relation = existing["relation"].asString();
    if (!IsUninstall() && relation == "downgrade") {  // upgrades/reinstalls are explained inline in the version row
        const std::wstring oldV = existing["version"].asWide(), newV = h["app"]["version"].asWide();
        InfoBarSeverity severity = InfoBarSeverity::Informational;
        std::wstring text;
        if (relation == "upgrade") text = Fmt("welcome.upgrade", {oldV, newV});
        else if (relation == "same") text = Fmt("welcome.reinstall", {oldV});
        else {
            const bool blocked = existing["blocked"].asBool();
            severity = blocked ? InfoBarSeverity::Error : InfoBarSeverity::Warning;
            text = Fmt(blocked ? "welcome.downgradeBlocked" : "welcome.downgrade", {oldV, newV});
        }
        WelcomeInfo().Severity(severity);
        WelcomeInfo().Message(text);
        WelcomeInfo().IsOpen(true);
    }
}

// "By installing, you accept the {0}." with {0} as a link to the license page.
void MainWindow::ApplyLicenseInline() {
    namespace Docs = winrt::Microsoft::UI::Xaml::Documents;
    const std::wstring sentence = Str("license.inline");
    const size_t at = sentence.find(L"{0}");
    const auto run = [](const std::wstring& text) {
        Docs::Run r;
        r.Text(text);
        return r;
    };
    auto inlines = LicenseInlineText().Inlines();
    inlines.Clear();
    if (at != std::wstring::npos && at > 0) inlines.Append(run(sentence.substr(0, at)));
    Docs::Hyperlink link;
    link.Inlines().Append(run(Str("license.inlineLink")));
    link.Click([this](auto&&, auto&&) {
        licenseReturn_ = page_;
        licenseOpen_ = -1;
        licenseFocusRow_ = 0;
        ShowPage(Page::License);
    });
    inlines.Append(link);
    if (at != std::wstring::npos && at + 3 < sentence.size()) inlines.Append(run(sentence.substr(at + 3)));
}

// Builds the controls the hello needs and fills them. Runs once per window; a language switch only changes the texts of
// these controls (RefreshLanguageTexts), unless the hello's controls differ.
void MainWindow::ApplyHello() {
    const Value& h = Hello();
    const Value& opts = h["options"];
    ApplyHeaderTexts();

    installDir_ = opts["installDir"].asWide();
    scope_ = opts["scope"].asWide();
    requiredBytes_ = h["requiredBytes"].asUint();
    freeBytes_ = h["freeBytes"].asUint();
    pathOk_ = opts["dirOk"].asBool(true);
    if (!pathOk_) {
        WelcomeDirError().Message(opts["dirMessage"].asWide());
        WelcomeDirError().IsOpen(true);
    }

    SetVisible(ScopePanel(), opts["canChangeScope"].asBool());
    ScopeRadios().SelectedIndex(scope_ == L"machine" ? 1 : 0);
    const Value& desktop = opts["desktopShortcut"];
    const Value& startMenu = opts["startMenuShortcut"];
    SetVisible(DesktopCheck(), desktop["visible"].asBool());
    SetVisible(StartMenuCheck(), startMenu["visible"].asBool());
    DesktopCheck().IsChecked(desktop["value"].asBool());
    StartMenuCheck().IsChecked(startMenu["value"].asBool());
    LaunchCheck().IsChecked(opts["launchAfter"]["value"].asBool());
    // Package-defined options (e.g. "Start when I sign in").
    for (const auto& choice : opts["choices"].array()) {
        CheckBox box;
        box.Content(box_value(choice["label"].asWide()));
        box.Tag(box_value(winrt::to_hstring(choice["id"].asString())));
        box.IsChecked(choice["value"].asBool());
        // A required component is listed so the user knows it is installed, but cannot be turned off.
        box.IsEnabled(!choice["required"].asBool());
        ChoicesPanel().Children().Append(box);
    }
    SetVisible(ChoicesPanel(), !opts["choices"].array().empty());
    // Package variants (e.g. shared runtime vs. self-contained): one radio button per build, with its size.
    variant_ = h["variant"].asString();
    const auto& variants = h["variants"].array();
    int selected = 0;
    for (size_t i = 0; i < variants.size(); ++i) {
        RadioButton radio;
        radio.Content(box_value(VariantCaption(variants[i])));
        VariantRadios().Items().Append(radio);
        if (variants[i]["id"].asString() == variant_) selected = static_cast<int>(i);
    }
    SetVisible(VariantPanel(), variants.size() > 1);
    if (variants.size() > 1) VariantRadios().SelectedIndex(selected);
    UpdateNotice();
    // Uninstall: optionally delete the app's settings and data too.
    BuildInputs();
    RemoveDataCheck().IsChecked(h["userData"]["value"].asBool());
    UserDataPaths().Text(h["userData"]["paths"].asWide());
    licenseBody_ = h["ui"]["licenseText"].asWide();
    if (LicenseInline()) ApplyLicenseInline();
    BuildLicenseList();
    UpdateLicenseView();
    BuildLinks();
    if (LanguagePickerOn() && LanguageCombo().Items().Size() == 0) FillLanguages();
    UpdateInfoLines();
    UpdateSpaceText();
    controlShape_ = ControlShape(h);
}

// The language changed and the hello needs the same controls as before: give each control its text in the new language
// and touch nothing else, so values, focus, selection and hover stay as they are and nothing is created or removed.
void MainWindow::RefreshLanguageTexts() {
    const Value& h = Hello();
    ApplyStaticText();
    ApplyHeaderTexts();

    for (const auto& child : ChoicesPanel().Children()) {
        auto box = child.try_as<CheckBox>();
        if (!box) continue;
        const std::string id = winrt::to_string(winrt::unbox_value<winrt::hstring>(box.Tag()));
        for (const auto& choice : h["options"]["choices"].array()) {
            if (choice["id"].asString() == id) box.Content(box_value(choice["label"].asWide()));
        }
    }
    const auto& variants = h["variants"].array();
    for (size_t i = 0; i < variants.size() && i < VariantRadios().Items().Size(); ++i) {
        if (auto radio = VariantRadios().Items().GetAt(static_cast<uint32_t>(i)).try_as<RadioButton>()) {
            radio.Content(box_value(VariantCaption(variants[i])));
        }
    }
    UpdateNotice();

    const auto& inputs = h["inputs"].array();
    for (size_t i = 0; i < inputs.size() && i < inputs_.size(); ++i) {
        InputField& field = inputs_[i];
        const std::wstring label = inputs[i]["label"].asWide(), description = inputs[i]["description"].asWide();
        if (field.combo) field.combo.Header(box_value(label));
        if (field.password) field.password.Header(box_value(label));
        if (field.text) field.text.Header(box_value(label));
        Automation::AutomationProperties::SetName(field.control, label);
        if (!description.empty()) Automation::AutomationProperties::SetHelpText(field.control, description);
        if (field.description) field.description.Text(description);
        if (field.combo) {
            const auto& choices = inputs[i]["choices"].array();
            for (size_t k = 0; k < choices.size() && k < field.combo.Items().Size(); ++k) {
                if (auto item = field.combo.Items().GetAt(static_cast<uint32_t>(k)).try_as<ComboBoxItem>()) {
                    item.Content(box_value(choices[k]["label"].asWide()));
                }
            }
        }
        if (field.touched && !fsui::UiChannel::Get().preview()) {
            // The error text was in the old language: ask again, without marking the field as pending.
            Value m;
            m.set("t", "checkInput");
            m.set("id", field.id);
            m.set("value", InputValue(field));
            fsui::UiChannel::Get().Send(m);
        }
    }

    const std::wstring license = h["ui"]["licenseText"].asWide();
    if (licenseBody_ != license) {
        licenseBody_ = license;
        LicenseAccept().IsChecked(false);  // the license text changed with the language: an acceptance of the old text does not carry over
    }
    if (LicenseInline()) ApplyLicenseInline();
    BuildLicenseList();  // the rows' texts are in the new language; the open row and the page stay
    UpdateLicenseView();
    RefreshLinkTexts();
    UpdateInfoLines();
}

bool MainWindow::LanguagePickerOn() const {
    const Value& ui = Hello()["ui"];
    return IsInstall() && !operationStarted_ && !fsui::UiChannel::Get().preview() && ui["languagePicker"].asBool() &&
           ui["languages"].array().size() > 1;
}

// The items are endonyms and do not change with the language, so this runs once; the selection is the user's.
void MainWindow::FillLanguages() {
    populatingLanguage_ = true;
    LanguageCombo().Items().Clear();
    const std::wstring current = Hello()["language"].asWide();
    int selected = -1, k = 0;
    for (const auto& language : Hello()["ui"]["languages"].array()) {
        ComboBoxItem item;
        item.Content(box_value(language["name"].asWide()));
        item.Tag(box_value(winrt::hstring(language["tag"].asWide())));
        LanguageCombo().Items().Append(item);
        if (fsetup::EqualsIgnoreCase(language["tag"].asWide(), current)) selected = k;
        ++k;
    }
    LanguageCombo().SelectedIndex(selected);
    populatingLanguage_ = false;
}

void MainWindow::OnLanguageChanged(IInspectable const&, SelectionChangedEventArgs const&) {
    if (populatingLanguage_ || page_ != Page::Welcome || !LanguagePickerOn()) return;
    auto item = LanguageCombo().SelectedItem().try_as<ComboBoxItem>();
    if (!item) return;
    const std::wstring tag(winrt::unbox_value<winrt::hstring>(item.Tag()));
    // Compared with what was asked for last, not with the language shown: choosing A, then back to the original language
    // before A's answer arrives, must still send the second request.
    if (fsetup::EqualsIgnoreCase(tag, requestedLanguage_.empty() ? Hello()["language"].asWide() : requestedLanguage_)) return;
    requestedLanguage_ = tag;
    Value m;
    m.set("t", "setLanguage");
    m.set("tag", tag);
    fsui::UiChannel::Get().Send(m);  // answered with a new hello (HandleMessage -> OnHelloChanged)
}

void MainWindow::OnHelloChanged(Value hello) {
    // The picker lives on the first page of an install; the answer may arrive after the user went on to the next page.
    if (!IsInstall() || operationStarted_ || page_ == Page::Progress || page_ == Page::Result) return;
    const Page page = page_;

    // What the user has set so far. The new hello only brings the defaults, in the new language.
    struct SavedInput {
        std::string id;
        std::wstring value;
        bool touched;
    };
    std::vector<SavedInput> savedInputs;
    for (const auto& field : inputs_) savedInputs.push_back({field.id, InputValue(field), field.touched});
    std::vector<std::pair<std::string, bool>> savedChoices;
    for (const auto& child : ChoicesPanel().Children()) {
        if (auto box = child.try_as<CheckBox>()) {
            savedChoices.emplace_back(winrt::to_string(winrt::unbox_value<winrt::hstring>(box.Tag())), box.IsChecked().Value());
        }
    }
    const bool desktop = DesktopCheck().IsChecked().Value(), startMenu = StartMenuCheck().IsChecked().Value(),
               launch = LaunchCheck().IsChecked().Value();
    const std::wstring scope = scope_, dir = installDir_;
    const std::string variant = variant_;
    const bool pathOk = pathOk_, pathDirty = pathDirty_;
    const uint64_t required = requiredBytes_, freeBytes = freeBytes_;

    fsui::UiChannel::Get().SetHello(std::move(hello));
    fsui::SetStringTable(Hello()["strings"]);
    const std::wstring language = Hello()["language"].asWide();
    if (!language.empty()) {
        RootGrid().Language(language);  // framework strings and CJK glyph selection
        try {
            winrt::Microsoft::Windows::Globalization::ApplicationLanguages::PrimaryLanguageOverride(language);
        } catch (...) {
            // Only affects strings the framework loads from now on.
        }
    }

    if (ControlShape(Hello()) == controlShape_) {
        // The usual case: the same options, variants, settings and links in another language. Nothing is created or
        // removed, so the check boxes do not blink and the focus stays on the language list.
        RefreshLanguageTexts();
        if (!pathOk_) RequestPathCheck(installDir_);  // the error text was in the old language
        ShowPage(page, true);
        return;
    }

    // The package's controls differ between the languages (not expected): build them again. ApplyHello appends to
    // these, so they start empty.
    ChoicesPanel().Children().Clear();
    VariantRadios().Items().Clear();
    InputsPanel().Children().Clear();
    inputs_.clear();
    LicenseInlineText().Inlines().Clear();
    WelcomeInfo().IsOpen(false);
    WelcomeDirError().IsOpen(false);
    // The license text changed with the language: an acceptance of the old text does not carry over.
    LicenseAccept().IsChecked(false);

    ApplyStaticText();
    ApplyHello();

    scope_ = scope;
    ScopeRadios().SelectedIndex(scope == L"machine" ? 1 : 0);
    installDir_ = dir;
    pathOk_ = pathOk;
    pathDirty_ = pathDirty;
    requiredBytes_ = required;
    freeBytes_ = freeBytes;
    WelcomeDirError().IsOpen(false);  // the hello's own verdict is about the default folder, not the user's
    DesktopCheck().IsChecked(desktop);
    StartMenuCheck().IsChecked(startMenu);
    LaunchCheck().IsChecked(launch);
    for (const auto& child : ChoicesPanel().Children()) {
        auto box = child.try_as<CheckBox>();
        if (!box || !box.IsEnabled()) continue;
        const std::string id = winrt::to_string(winrt::unbox_value<winrt::hstring>(box.Tag()));
        for (const auto& [savedId, value] : savedChoices) {
            if (savedId == id) box.IsChecked(value);
        }
    }
    const auto& variants = Hello()["variants"].array();
    for (size_t i = 0; i < variants.size() && variants.size() > 1; ++i) {
        if (variants[i]["id"].asString() == variant) VariantRadios().SelectedIndex(static_cast<int>(i));
    }
    variant_ = variant;
    requiredBytes_ = required;
    for (auto& field : inputs_) {
        for (const auto& saved : savedInputs) {
            if (saved.id != field.id) continue;
            field.touched = saved.touched;  // an edited field is checked again, which also re-words its error
            if (field.text) field.text.Text(saved.value);
            else if (field.password) field.password.Password(saved.value);
            else if (field.combo) {
                for (uint32_t i = 0; i < field.combo.Items().Size(); ++i) {
                    auto item = field.combo.Items().GetAt(i).try_as<ComboBoxItem>();
                    if (item && std::wstring(winrt::unbox_value<winrt::hstring>(item.Tag())) == saved.value) {
                        field.combo.SelectedIndex(static_cast<int>(i));
                        break;
                    }
                }
            }
        }
    }
    if (!pathOk_) RequestPathCheck(installDir_);  // the error text was in the old language

    ShowPage(page);
    if (page == Page::Welcome && LanguagePickerOn()) LanguageCombo().Focus(FocusState::Programmatic);  // still on the picker
}

namespace {
// GitHub's mark (Octicons "mark-github", MIT), 16 x 16.
constexpr wchar_t kGitHubMark[] =
    L"M8 0c4.42 0 8 3.58 8 8a8.013 8.013 0 0 1-5.45 7.59c-.4.08-.55-.17-.55-.38 0-.27.01-1.13.01-2.2 0-.75-.25-1.23-.54-1.48 "
    L"1.78-.2 3.65-.88 3.65-3.95 0-.88-.31-1.59-.82-2.15.08-.2.36-1.02-.08-2.12 0 0-.67-.22-2.2.82-.64-.18-1.32-.27-2-.27-.68 "
    L"0-1.36.09-2 .27-1.53-1.03-2.2-.82-2.2-.82-.44 1.1-.16 1.92-.08 2.12-.51.56-.82 1.28-.82 2.15 0 3.06 1.86 3.75 3.64 3.95-.23.2"
    L"-.44.55-.51 1.07-.46.21-1.61.55-2.33-.66-.15-.24-.6-.83-1.23-.82-.67.01-.27.38.01.53.34.19.73.9.82 1.13.16.45.68 1.31 2.69.94 "
    L"0 .67.01 1.3.01 1.49 0 .21-.15.45-.55.38A7.995 7.995 0 0 1 0 8c0-4.42 3.58-8 8-8Z";
constexpr double kLinkSpacing = 4;
constexpr double kLinkChrome = 16 + 8 + 2 * 8;  // icon, icon-to-text gap, button padding

IconElement LinkIcon(const std::string& kind) {
    if (kind == "github") {
        PathIcon icon;
        icon.Data(Markup::XamlBindingHelper::ConvertValue(xaml_typename<Geometry>(), box_value(kGitHubMark)).as<Geometry>());
        icon.Width(16);
        icon.Height(16);
        return icon;
    }
    FontIcon icon;
    icon.FontSize(16);
    icon.Glyph(kind == "website" ? L"\xE774"          // Globe
               : kind == "releaseNotes" ? L"\xE8A5"   // Document
               : kind == "support" ? L"\xE897"        // Help
                                    : L"\xE71B");     // Link
    return icon;
}
}  // namespace

void MainWindow::BuildLinks() {
    // Icon + label link buttons (the address is the tooltip, so users see where a link goes); the bootstrapper opens
    // a link by index, never with an elevated token. LayoutLinks wraps them into rows.
    linkButtons_.clear();
    linkWidths_.clear();
    const auto& links = Hello()["links"].array();
    for (size_t i = 0; i < links.size(); ++i) {
        const std::wstring label = links[i]["label"].asWide();
        const std::wstring url = links[i]["url"].asWide();
        TextBlock text;
        text.Text(label);
        text.VerticalAlignment(VerticalAlignment::Center);
        StackPanel content;
        content.Orientation(Orientation::Horizontal);
        content.Spacing(8);
        auto icon = LinkIcon(links[i]["icon"].asString());
        icon.VerticalAlignment(VerticalAlignment::Center);
        content.Children().Append(icon);
        content.Children().Append(text);
        HyperlinkButton button;
        button.Content(content);
        button.Padding(ThicknessHelper::FromLengths(8, 5, 8, 6));
        ToolTipService::SetToolTip(button, box_value(url));
        Automation::AutomationProperties::SetName(button, label);
        Automation::AutomationProperties::SetHelpText(button, url);
        button.Click([this, i](auto&&, auto&&) { OpenLink(i); });
        text.Measure(Windows::Foundation::Size{1e6f, 1e6f});
        linkButtons_.push_back(button);
        linkWidths_.push_back(text.DesiredSize().Width + kLinkChrome);
    }
    linksWidth_ = -1;
    LayoutLinks(LinksPanel().ActualWidth() > 0 ? LinksPanel().ActualWidth() : 10000);
}

void MainWindow::RefreshLinkTexts() {
    const auto& links = Hello()["links"].array();
    for (size_t i = 0; i < links.size() && i < linkButtons_.size(); ++i) {
        const std::wstring label = links[i]["label"].asWide();
        auto text = linkButtons_[i].Content().as<StackPanel>().Children().GetAt(1).as<TextBlock>();
        text.Text(label);
        Automation::AutomationProperties::SetName(linkButtons_[i], label);
        text.Measure(Windows::Foundation::Size{1e6f, 1e6f});
        linkWidths_[i] = text.DesiredSize().Width + kLinkChrome;
    }
    linksWidth_ = -1;
    LayoutLinks(LinksPanel().ActualWidth() > 0 ? LinksPanel().ActualWidth() : 10000);
}

void MainWindow::LayoutLinks(double width) {
    if (width == linksWidth_) return;
    linksWidth_ = width;
    auto rows = LinksPanel().Children();
    for (auto const& row : rows) row.as<StackPanel>().Children().Clear();
    rows.Clear();
    StackPanel row{nullptr};
    double used = 0;
    for (size_t i = 0; i < linkButtons_.size(); ++i) {
        if (!row || used + kLinkSpacing + linkWidths_[i] > width) {
            row = StackPanel();
            row.Orientation(Orientation::Horizontal);
            row.Spacing(kLinkSpacing);
            rows.Append(row);
            used = 0;
        } else {
            used += kLinkSpacing;
        }
        row.Children().Append(linkButtons_[i]);
        used += linkWidths_[i];
    }
}

void MainWindow::OnLinksSizeChanged(IInspectable const&, SizeChangedEventArgs const& e) {
    if (e.NewSize().Width != e.PreviousSize().Width) LayoutLinks(e.NewSize().Width);
}

void MainWindow::OpenLink(size_t index) {
    Value m;
    m.set("t", "openLink");
    m.set("index", static_cast<uint64_t>(index));
    fsui::UiChannel::Get().Send(m);
}

void MainWindow::UpdateInfoLines() {
    const Value& h = Hello();
    const auto row = [](TextBlock const& label, UIElement const& value, bool visible) {
        SetVisible(label, visible);
        SetVisible(value, visible);
    };
    const std::wstring publisher = h["app"]["publisher"].asWide();
    PublisherLine().Text(publisher);
    row(PublisherLabel(), PublisherLine(), !publisher.empty());

    const std::wstring version = h["app"]["version"].asWide();
    const std::wstring installed = h["existing"]["version"].asWide();
    const std::string relation = h["existing"]["relation"].asString();
    std::wstring versionText = version;
    if (page_ == Page::Welcome && !IsUninstall()) {
        if (relation == "upgrade") versionText = Fmt("version.upgrade", {installed, version});
        else if (relation == "same") versionText = Fmt("version.same", {version});
        else if (relation == "downgrade") versionText = Fmt("version.downgrade", {installed, version});
    }
    VersionLine().Text(versionText);
    row(VersionLabel(), VersionLine(), versionText != version);  // the title already shows the plain version

    // Long paths: keep the drive + first folder and as many trailing folders as fit, collapse the middle (like the
    // shell's path ellipsis), so the app folder - the part users care about - is always visible.
    std::wstring shown = installDir_;
    constexpr size_t kMaxChars = 52;  // one line next to "Change"
    if (shown.size() > kMaxChars) {
        std::vector<std::wstring> parts;
        for (size_t start = 0; start <= shown.size();) {
            size_t end = shown.find(L'\\', start);
            if (end == std::wstring::npos) end = shown.size();
            parts.push_back(shown.substr(start, end - start));
            start = end + 1;
        }
        if (parts.size() > 3) {
            const std::wstring head = parts[0] + L"\\" + parts[1] + L"\\…";
            std::wstring tail = parts.back();
            for (size_t i = parts.size() - 2; i > 1 && head.size() + 1 + parts[i].size() + 1 + tail.size() <= kMaxChars; --i) {
                tail = parts[i] + L"\\" + tail;
            }
            shown = head + L"\\" + tail;
        }
    }
    LocationLine().Text(shown);
    ToolTipService::SetToolTip(LocationLine(), box_value(installDir_));
    row(LocationLabelDetail(), LocationRow(), !installDir_.empty());
    // "Change" only changes the folder, and only when the package allows it (never during an update).
    SetVisible(ChangeLink(), page_ == Page::Welcome && !IsUninstall() && h["options"]["canChangeDir"].asBool());

    SizeLine().Text(fsetup::FormatBytes(requiredBytes_));
    row(SizeLabel(), SizeLine(), IsInstall() && requiredBytes_ > 0 && page_ != Page::Result);
}
void MainWindow::UpdateSpaceText() { UpdateInfoLines(); }

const fsetup::json::Value* MainWindow::SelectedVariant() const {
    for (const auto& v : Hello()["variants"].array()) {
        if (v["id"].asString() == variant_) return &v;
    }
    return nullptr;
}

// Running copies of the app and missing prerequisites (for the chosen variant), in one notice on the first page.
void MainWindow::UpdateNotice() {
    const Value& h = Hello();
    const Value* v = IsInstall() ? SelectedVariant() : nullptr;
    std::wstring notice = !IsInstall() ? std::wstring() : v ? (*v)["prerequisites"].asWide() : h["prerequisites"].asWide();
    // Programs that will be closed: running copies of the app, and others using its files (Restart Manager).
    const std::wstring locking = h["lockingApps"].asWide();
    if (!locking.empty()) notice = Fmt("welcome.lockingApps", {AppName(), locking}) + (notice.empty() ? L"" : L"\n" + notice);
    const std::wstring running = h["runningApps"].asWide();
    if (!running.empty()) notice = Fmt("welcome.running", {running}) + (notice.empty() ? L"" : L"\n" + notice);
    RunningInfo().Message(notice);
    RunningInfo().IsOpen(!notice.empty());
    VariantDescription().Text(v ? (*v)["description"].asWide() : std::wstring());
    SetVisible(VariantDescription(), v && !(*v)["description"].asWide().empty());
}

void MainWindow::OnVariantChanged(IInspectable const&, SelectionChangedEventArgs const&) {
    const int index = VariantRadios().SelectedIndex();
    const auto& variants = Hello()["variants"].array();
    if (index < 0 || static_cast<size_t>(index) >= variants.size()) return;
    variant_ = variants[static_cast<size_t>(index)]["id"].asString();
    requiredBytes_ = variants[static_cast<size_t>(index)]["requiredBytes"].asUint(requiredBytes_);
    UpdateNotice();
    UpdateInfoLines();
}

bool MainWindow::HasOptions() const {
    if (IsUninstall()) return false;
    const Value& o = Hello()["options"];
    return Hello()["variants"].array().size() > 1 || o["canChangeScope"].asBool() || o["desktopShortcut"]["visible"].asBool() ||
           o["startMenuShortcut"]["visible"].asBool() || !o["choices"].array().empty();
}

bool MainWindow::ShowsLicense() const { return IsInstall() && !Hello()["ui"]["licenseText"].asString().empty(); }
bool MainWindow::LicenseInline() const { return ShowsLicense() && Hello()["ui"]["licenseStyle"].asString() == "inline"; }
bool MainWindow::LicenseStep() const { return ShowsLicense() && Hello()["ui"]["licenseStyle"].asString() == "step"; }
bool MainWindow::LaunchOffered() const { return IsInstall() && Hello()["options"]["launchAfter"]["visible"].asBool(); }
bool MainWindow::HasInputsPage() const { return Hello()["inputsPage"].asBool() && !inputs_.empty(); }
bool MainWindow::NeedsElevation() const { return scope_ == L"machine" && !Hello()["elevated"].asBool(); }

std::wstring MainWindow::PrimaryVerb() const {
    if (IsUninstall()) return Str("button.uninstall");
    if (IsModify()) return Str("modify.change");
    const std::string relation = Hello()["existing"]["relation"].asString();
    if (relation == "upgrade") return Str("button.update");
    if (relation == "same") return Str("button.reinstall");
    return Str("button.install");
}

void MainWindow::ShowPage(Page page, bool keepFocus) {
    page_ = page;
    const bool summary = page == Page::Welcome || page == Page::Progress || page == Page::Result;
    SetVisible(SummaryPage(), summary);
    SetVisible(InputsPage(), page == Page::Inputs);
    SetVisible(BannerImage(), page == Page::Welcome && BannerImage().Source() != nullptr);
    SetVisible(SignaturePanel(), page == Page::Welcome && !SignatureText().Text().empty());
    SetVisible(RepairNote(), page == Page::Welcome && CanRepair());
    SetVisible(UpdateInfo(), page == Page::Welcome && UpdateInfo().IsOpen());
    SetVisible(InlineOptions(), page == Page::Welcome && HasOptions());
    SetVisible(LicensePage(), page == Page::License);
    SetVisible(PageScroller(), page != Page::License);
    SetVisible(ResultExtras(), page == Page::Result);
    SetVisible(StatusIcon(), page == Page::Result);
    if (page != Page::Result) {
        SetVisible(OpenFolderLink(), false);
        SetVisible(ViewLogLink(), false);
    }
    // Notices about the existing installation only make sense before starting.
    SetVisible(WelcomeInfo(), page == Page::Welcome);
    SetVisible(RunningInfo(), page == Page::Welcome);
    SetVisible(UserDataPanel(), page == Page::Welcome && IsUninstall() && Hello()["userData"]["visible"].asBool());
    SetVisible(WelcomeDirError(), page == Page::Welcome);
    SetVisible(DescriptionText(), page == Page::Welcome && !DescriptionText().Text().empty());
    // Links: on the first page of an install, and after a successful install or change (release notes, support). Not on
    // the "Change" page, where the options and an update notice need the room above the fold.
    const bool links = !IsUninstall() && !Hello()["links"].array().empty() &&
                       ((page == Page::Welcome && IsInstall()) || (page == Page::Result && result_ == ResultKind::Success));
    SetVisible(LinksPanel(), links);
    SetVisible(LicenseInlineText(), page == Page::Welcome && LicenseInline());
    const bool picker = page == Page::Welcome && LanguagePickerOn();
    SetVisible(LanguageLabel(), picker);
    SetVisible(LanguageCombo(), picker);
    if (page == Page::License) UpdateLicenseView();

    if (page == Page::Welcome) {
        const std::string relation = Hello()["existing"]["relation"].asString();
        const char* key = IsUninstall()            ? "ask.uninstall"
                          : relation == "upgrade"  ? "ask.update"
                          : relation == "same"     ? "ask.reinstall"
                                                   : "ask.install";
        QuestionText().Text(IsModify() ? Fmt("modify.title", {AppName()}) : Fmt(key, {AppName(), Hello()["app"]["version"].asWide()}));
        UpdateInfoLines();
    } else if (page == Page::Progress) {
        if (IsModify()) QuestionText().Text(Fmt(repairing_ ? "modify.repairing" : "progress.title.modify", {AppName()}));
        else QuestionText().Text(Fmt(IsUninstall() ? "progress.uninstalling" : "progress.installing", {AppName(), Hello()["app"]["version"].asWide()}));
        UpdateInfoLines();
    } else {
        UpdateInfoLines();
    }
    UpdateFooter();
    if (keepFocus) return;
    if (page == Page::Inputs && !inputs_.empty()) {
        const InputField& first = inputs_.front();
        if (first.text) first.text.Focus(FocusState::Programmatic);
        else if (first.password) first.password.Focus(FocusState::Programmatic);
        else if (first.combo) first.combo.Focus(FocusState::Programmatic);
    } else if (LicenseReadOnly()) {
        FocusLicense();
    } else if (PrimaryButton().Visibility() == Visibility::Visible && PrimaryButton().IsEnabled()) {
        PrimaryButton().Focus(FocusState::Programmatic);
    } else if (CancelButton().Visibility() == Visibility::Visible && CancelButton().IsEnabled()) {
        CancelButton().Focus(FocusState::Programmatic);
    }
}

void MainWindow::UpdateFooter() {
    const bool blocked = Hello()["existing"]["blocked"].asBool();
    bool secondaryVisible = false, backVisible = false, primaryVisible = true, primaryEnabled = true, shield = false;
    std::wstring secondary, back = Str("button.back"), primary, cancel = Str("button.cancel");

    switch (page_) {
        case Page::Welcome: {  // options are on this page; "Change" picks the folder
            const bool more = HasInputsPage() || LicensePageInFlow();
            secondaryVisible = CanRepair();  // "Change <App>": Repair next to Change (not a back action: stays at the right)
            secondary = Str("modify.repair");
            primary = more ? Str("button.next") : PrimaryVerb();
            shield = !more && NeedsElevation();
            primaryEnabled = !blocked && pathOk_ && !pathDirty_;
            break;
        }
        case Page::Inputs:
            backVisible = true;
            primary = LicensePageInFlow() ? Str("button.next") : PrimaryVerb();
            shield = !LicensePageInFlow() && NeedsElevation();
            primaryEnabled = InputsValid() && pathOk_ && !pathDirty_;
            break;
        case Page::License:
            // Reading (inline style, or a row's text): the back button is the only one, so it is clear it closes the text.
            backVisible = true;
            if (LicenseRowOpen()) back = Str("license.backToList");
            else if (ReadingLicense()) back = Str("license.backToSetup");
            primaryVisible = !LicenseReadOnly();
            primary = PrimaryVerb();
            shield = NeedsElevation();
            primaryEnabled = (!LicenseNeedsAccept() || LicenseAccept().IsChecked().Value()) && pathOk_ && !pathDirty_ &&
                             (!HasInputsPage() || InputsValid());
            break;
        case Page::Progress:
            primaryVisible = false;
            break;
        case Page::Result:
            cancel = Str("button.close");
            if (result_ == ResultKind::Success) {
                primaryVisible = canLaunch_;
                primary = Str("button.launch");
            } else if (result_ == ResultKind::Failed) {
                primaryVisible = retryable_;
                primary = Str("button.retry");
            } else {
                primaryVisible = false;
            }
            break;
    }
    // The checkbox shares the left of the bar with the back button: it is only for the first page (its value is kept).
    SetVisible(LaunchCheck(), page_ == Page::Welcome && LaunchOffered());
    SetVisible(ProgressPanel(), page_ == Page::Progress);
    SetVisible(SecondaryButton(), secondaryVisible);
    // Every back action is one ordinary button at the left.
    SetVisible(BackButton(), backVisible);
    BackButton().Content(box_value(back));
    SetVisible(CancelButton(), !LicenseReadOnly());
    SecondaryButton().Content(box_value(secondary));
    SetVisible(PrimaryButton(), primaryVisible);
    PrimaryText().Text(primary);
    Automation::AutomationProperties::SetName(PrimaryButton(), primary);
    PrimaryButton().IsEnabled(primaryEnabled);
    SetVisible(PrimaryShield(), shield);
    CancelButton().Content(box_value(cancel));
    CancelButton().IsEnabled(page_ != Page::Progress || (cancellable_ && !cancelRequested_));
}

void MainWindow::OnPrimaryClick(IInspectable const&, RoutedEventArgs const&) {
    switch (page_) {
        case Page::Welcome:
            if (HasInputsPage()) ShowPage(Page::Inputs);
            else if (LicensePageInFlow()) EnterLicense();
            else StartInstall();
            break;
        case Page::Inputs:
            if (!InputsValid()) break;
            if (LicensePageInFlow()) EnterLicense();
            else StartInstall();
            break;
        case Page::License: StartInstall(); break;
        case Page::Progress: break;
        case Page::Result:
            if (result_ == ResultKind::Failed) {
                result_ = ResultKind::None;
                ShowPage(Page::Welcome);
            } else if (result_ == ResultKind::Success) {
                Finish(true);
            }
            break;
    }
}

// The secondary button is for actions that are not a way back: Repair on the first page of "Change".
void MainWindow::OnSecondaryClick(IInspectable const&, RoutedEventArgs const&) {
    if (page_ == Page::Welcome && CanRepair()) StartRepair();
}

void MainWindow::OnBackClick(IInspectable const&, RoutedEventArgs const&) {
    switch (page_) {
        case Page::Inputs: ShowPage(Page::Welcome); break;
        case Page::License: LicenseBack(); break;
        default: break;
    }
}

void MainWindow::OnCancelClick(IInspectable const&, RoutedEventArgs const&) { RequestClose(); }

void MainWindow::Finish(bool launch) {
    Value m;
    m.set("t", "finish");
    m.set("launch", launch);
    fsui::UiChannel::Get().Send(m);
    closing_ = true;
    Close();
}

void MainWindow::RequestClose() {
    if (page_ == Page::Progress) {
        if (cancellable_ && !cancelRequested_) ConfirmCancel();
        return;
    }
    if (page_ == Page::Result && result_ == ResultKind::Success) {
        Finish(false);
        return;
    }
    fsui::UiChannel::Get().SendType("close");
    closing_ = true;
    Close();
}

winrt::fire_and_forget MainWindow::ConfirmCancel() {
    if (dialogOpen_) co_return;
    dialogOpen_ = true;
    auto weak = get_weak();
    ContentDialog dialog;
    dialog.XamlRoot(Content().XamlRoot());
    dialog.RequestedTheme(RootGrid().ActualTheme());
    dialog.Title(box_value(Str(IsUninstall() ? "cancel.title.uninstall" : IsModify() ? "cancel.title.modify" : "cancel.title")));
    dialog.Content(box_value(Str("cancel.body")));
    dialog.PrimaryButtonText(Str("cancel.confirm"));
    dialog.CloseButtonText(Str("cancel.continue"));
    dialog.DefaultButton(ContentDialogButton::Close);
    const auto choice = co_await dialog.ShowAsync();
    auto self = weak.get();
    if (!self) co_return;
    self->dialogOpen_ = false;
    if (choice == ContentDialogResult::Primary && self->page_ == Page::Progress && self->cancellable_) {
        self->cancelRequested_ = true;
        self->ProgressStage().Text(Str("state.Cancelling"));
        self->UpdateFooter();
        fsui::UiChannel::Get().SendType("cancel");
    }
}

void MainWindow::BeginProgress() {
    operationStarted_ = true;  // the controller refuses a language change from now on
    cancelRequested_ = false;
    cancellable_ = true;
    result_ = ResultKind::None;
    ProgressStage().Text(Str("state.Validating"));
    ProgressBarControl().IsIndeterminate(true);
    ProgressBarControl().Value(0);
    ProgressDetail().Text(L"");
    ProgressPercent().Text(L"");
    ShowPage(Page::Progress);
}

void MainWindow::StartRepair() {
    repairing_ = true;
    BeginProgress();
    if (fsui::UiChannel::Get().preview()) {
        RunPreviewProgress();
        return;
    }
    fsui::UiChannel::Get().SendType("repair");
}

void MainWindow::StartInstall() {
    repairing_ = false;
    BeginProgress();

    if (fsui::UiChannel::Get().preview()) {
        RunPreviewProgress();
        return;
    }
    Value options;
    options.set("removeUserData", IsUninstall() && RemoveDataCheck().IsChecked().Value());
    options.set("installDir", installDir_);
    options.set("scope", scope_);
    options.set("desktopShortcut", DesktopCheck().IsChecked().Value());
    options.set("startMenuShortcut", StartMenuCheck().IsChecked().Value());
    Value choices = Value::MakeObject();
    for (const auto& child : ChoicesPanel().Children()) {
        if (auto box = child.try_as<CheckBox>()) {
            choices.set(winrt::to_string(winrt::unbox_value<winrt::hstring>(box.Tag())), box.IsChecked().Value());
        }
    }
    options.set("choices", choices);
    options.set("variant", variant_);
    Value inputs = Value::MakeObject();
    for (const auto& field : inputs_) inputs.set(field.id, InputValue(field));
    options.set("inputs", inputs);
    Value m;
    m.set("t", "start");
    m.set("options", options);
    fsui::UiChannel::Get().Send(m);
}

winrt::fire_and_forget MainWindow::RunPreviewProgress() {
    // Builder preview only: there is no engine, so the progress state is shown at a fixed point for a moment and then
    // the completion page appears. Real installs are driven exclusively by engine "progress" messages.
    auto weak = get_weak();
    Value p;
    p.set("state", "Installing");
    p.set("fraction", 0.45);
    p.set("detail", "bin\\" + fsetup::WideToUtf8(AppName()) + ".exe");
    p.set("cancellable", true);
    OnProgress(p);
    DispatcherTimer timer;
    timer.Interval(std::chrono::milliseconds(1800));
    timer.Tick([weak, timer](auto&&, auto&&) {
        timer.Stop();
        auto self = weak.get();
        if (!self || self->page_ != Page::Progress) return;
        Value done;
        done.set("result", self->cancelRequested_ ? "cancelled" : "success");
        done.set("canLaunch", true);
        self->LaunchCheck().IsChecked(false);  // never "launch" in a preview
        self->OnDone(done);
    });
    timer.Start();
    co_return;
}

void MainWindow::HandleMessage(Value message) {
    const std::string& type = message["t"].asString();
    if (type == "progress") OnProgress(message);
    else if (type == "done") OnDone(message);
    else if (type == "pathCheck") OnPathCheck(message);
    else if (type == "inputCheck") OnInputCheck(message);
    else if (type == "updateCheck") OnUpdateCheck(message);
    else if (type == "hello") OnHelloChanged(std::move(message));  // the answer to setLanguage
}

void MainWindow::OnUpdateCheck(const Value& m) {
    if (!IsModify() || !m["available"].asBool()) return;  // up to date or offline: nothing to show
    UpdateInfo().Message(Fmt("modify.updateAvailable", {m["version"].asWide()}));
    UpdateInfo().IsOpen(true);
    SetVisible(UpdateInfo(), page_ == Page::Welcome);
    // The answer arrives after the page is laid out; with a banner and several options the notice can end up below the
    // fold, where nobody would see the offer.
    if (page_ == Page::Welcome) {
        UpdateInfo().UpdateLayout();
        UpdateInfo().StartBringIntoView();
    }
}

void MainWindow::OnUpdateClick(IInspectable const&, RoutedEventArgs const&) {
    if (page_ != Page::Welcome) return;
    UpdateButton().IsEnabled(false);
    PrimaryButton().IsEnabled(false);
    SecondaryButton().IsEnabled(false);
    fsui::UiChannel::Get().SendType("installUpdate");  // the updater opens its own window; setup ends this session
}

void MainWindow::OnProgress(const Value& m) {
    if (fsui::g_simulate == L"crash-after-ready") SimulatedCrash();
    if (page_ != Page::Progress) ShowPage(Page::Progress);
    const std::string state = m["state"].asString();
    if (!cancelRequested_ || state == "RollingBack") ProgressStage().Text(Str("state." + state));
    const double fraction = m["fraction"].asDouble(-1);
    if (fraction < 0) {
        ProgressBarControl().IsIndeterminate(true);
        ProgressPercent().Text(L"");
    } else {
        ProgressBarControl().IsIndeterminate(false);
        ProgressBarControl().Value(fraction * 100.0);
        ProgressPercent().Text(fsetup::Printf(L"%d%%", static_cast<int>(fraction * 100.0)));
    }
    ProgressDetail().Text(m["detail"].asWide());
    const bool cancellable = m["cancellable"].asBool(true);
    if (cancellable != cancellable_) {
        cancellable_ = cancellable;
        UpdateFooter();
    }
}

void MainWindow::OnDone(const Value& m) {
    const std::string result = m["result"].asString();
    const std::wstring name = AppName();
    const bool uninstall = IsUninstall();
    logPath_ = m["log"].asWide();
    if (!m["installDir"].asWide().empty()) installDir_ = m["installDir"].asWide();
    canLaunch_ = IsInstall() && result == "success" && m["canLaunch"].asBool();
    retryable_ = m["retryable"].asBool(true);
    const bool modify = IsModify(), repair = m["operation"].asString() == "repair";
    const std::string repairResult = m["repair"].asString();

    // Passive mode closes itself after a success (the bootstrapper relaunches the app if the updater asked for it).
    if (result == "success" && Hello()["passive"].asBool()) {
        Finish(false);
        return;
    }
    // "Launch when ready": start the app and close, like the App Installer.
    if (canLaunch_ && LaunchOffered() && LaunchCheck().IsChecked().Value() && !fsui::UiChannel::Get().preview()) {
        Finish(true);
        return;
    }

    SetVisible(ResultCode(), false);
    SetVisible(ResultDetails(), false);
    SetVisible(OpenFolderLink(), false);
    SetVisible(ViewLogLink(), !logPath_.empty());

    std::wstring body;
    if (result == "success") {
        result_ = ResultKind::Success;
        StatusIcon().Glyph(L"");
        StatusIcon().Foreground(ThemeBrush(L"SystemFillColorSuccessBrush"));
        const bool updated = Hello()["existing"]["relation"].asString() == "upgrade";
        QuestionText().Text(Fmt(uninstall ? "done.uninstalled" : updated ? "done.updated" : "done.installed", {name, Hello()["app"]["version"].asWide()}));
        body = uninstall ? std::wstring() : Hello()["ui"]["finishText"].asWide();
        if (uninstall && m["leftovers"].asBool()) body = Fmt("result.leftovers", {installDir_});
        if (repair && repairResult == "noProblems") {
            QuestionText().Text(Str("result.noProblems.title"));
            body = Fmt("modify.noProblems", {name});
        } else if (repair) {
            QuestionText().Text(Fmt("result.success.title.repair", {name}));
            body = Fmt("result.success.body.repair", {name});
        } else if (modify) {
            QuestionText().Text(Fmt("result.success.title.modify", {name}));
            body = Fmt("result.success.body.modify", {name});
        }
        if (m["rebootRequired"].asBool()) body += (body.empty() ? L"" : L"\n\n") + Str("result.rebootRequired");
        SetVisible(OpenFolderLink(), IsInstall() && !installDir_.empty());
        SetVisible(ViewLogLink(), false);
    } else if (result == "cancelled") {
        result_ = ResultKind::Cancelled;
        StatusIcon().Glyph(L"");
        StatusIcon().Foreground(ThemeBrush(L"SystemFillColorCautionBrush"));
        QuestionText().Text(Str(uninstall ? "result.cancelled.title.uninstall" : modify ? "result.cancelled.title.modify" : "result.cancelled.title"));
        body = Str(m["restored"].asBool() ? "result.restored" : "result.noChanges");
    } else {
        result_ = ResultKind::Failed;
        StatusIcon().Glyph(L"");
        StatusIcon().Foreground(ThemeBrush(L"SystemFillColorCriticalBrush"));
        QuestionText().Text(Str(uninstall ? "result.failed.title.uninstall"
                                : repair  ? "result.failed.title.repair"
                                : modify  ? "result.failed.title.modify"
                                          : "result.failed.title"));
        body = m["message"].asWide();
        if (m["restored"].asBool()) body += L"\n" + Str("result.restored");
        else if (m["noChanges"].asBool()) body += L"\n" + Str("result.noChanges");
        ResultCode().Text(Fmt("result.code", {std::to_wstring(m["code"].asInt()), m["codeName"].asWide()}));
        SetVisible(ResultCode(), true);
        const std::wstring detail = m["detail"].asWide();
        ResultDetailText().Text(detail);
        SetVisible(ResultDetails(), !detail.empty());
    }
    SetLine(ResultBody(), body);
    std::wstring warnings;
    for (const auto& w : m["warnings"].array()) warnings += (warnings.empty() ? L"" : L"\n") + w.asWide();
    ResultWarnings().Title(Str("result.warnings"));
    ResultWarnings().Message(warnings);
    ResultWarnings().IsOpen(!warnings.empty());
    ShowPage(Page::Result);
}

// ---- Settings page (package inputs) -------------------------------------------------------------------------------

void MainWindow::BuildInputs() {
    auto weak = get_weak();
    for (const auto& input : Hello()["inputs"].array()) {
        InputField field;
        field.id = input["id"].asString();
        field.type = input["type"].asString();
        field.required = input["required"].asBool();
        field.ok = input["ok"].asBool(true);
        const size_t index = inputs_.size();
        const std::wstring label = input["label"].asWide(), description = input["description"].asWide(), value = input["value"].asWide();
        Control control{nullptr};
        if (field.type == "choice") {
            ComboBox combo;
            int selected = -1, k = 0;
            for (const auto& choice : input["choices"].array()) {
                ComboBoxItem item;
                item.Content(box_value(choice["label"].asWide()));
                item.Tag(box_value(winrt::hstring(choice["value"].asWide())));
                combo.Items().Append(item);
                if (choice["value"].asWide() == value) selected = k;
                ++k;
            }
            combo.SelectedIndex(selected);
            combo.HorizontalAlignment(HorizontalAlignment::Stretch);
            combo.SelectionChanged([weak, index](auto&&, auto&&) {
                if (auto self = weak.get()) self->OnInputEdited(index);
            });
            field.combo = combo;
            control = combo;
        } else if (field.type == "password") {
            PasswordBox box;
            box.Password(value);
            box.MaxLength(4096);
            box.PasswordChanged([weak, index](auto&&, auto&&) {
                if (auto self = weak.get()) self->OnInputEdited(index);
            });
            field.password = box;
            control = box;
        } else {
            TextBox box;
            box.Text(value);
            box.MaxLength(4096);
            box.TextChanged([weak, index](auto&&, auto&&) {
                if (auto self = weak.get()) self->OnInputEdited(index);
            });
            field.text = box;
            control = box;
        }
        if (field.combo) field.combo.Header(box_value(label));
        if (field.password) field.password.Header(box_value(label));
        if (field.text) field.text.Header(box_value(label));
        control.MaxWidth(480);
        control.HorizontalAlignment(HorizontalAlignment::Stretch);
        Automation::AutomationProperties::SetName(control, label);
        if (!description.empty()) Automation::AutomationProperties::SetHelpText(control, description);
        Automation::AutomationProperties::SetIsRequiredForForm(control, field.required);

        StackPanel group;
        group.Spacing(4);
        group.Children().Append(control);
        if (!description.empty()) {
            TextBlock help;
            help.Style(ThemeStyle(L"CaptionTextBlockStyle"));
            help.TextWrapping(TextWrapping::Wrap);
            help.Foreground(ThemeBrush(L"TextFillColorSecondaryBrush"));
            help.Text(description);
            group.Children().Append(help);
        }
        TextBlock error;
        error.Style(ThemeStyle(L"CaptionTextBlockStyle"));
        error.TextWrapping(TextWrapping::Wrap);
        error.Foreground(ThemeBrush(L"SystemFillColorCriticalBrush"));
        error.Visibility(Visibility::Collapsed);
        Automation::AutomationProperties::SetLiveSetting(error, Automation::Peers::AutomationLiveSetting::Polite);
        group.Children().Append(error);
        field.error = error;
        field.control = control;
        if (!description.empty()) field.description = group.Children().GetAt(1).as<TextBlock>();
        InputsPanel().Children().Append(group);
        inputs_.push_back(std::move(field));
    }
}

std::wstring MainWindow::InputValue(const InputField& field) const {
    if (field.text) return std::wstring(field.text.Text());
    if (field.password) return std::wstring(field.password.Password());
    if (field.combo) {
        if (auto item = field.combo.SelectedItem().try_as<ComboBoxItem>()) return std::wstring(winrt::unbox_value<winrt::hstring>(item.Tag()));
    }
    return {};
}

bool MainWindow::InputsValid() const {
    return std::all_of(inputs_.begin(), inputs_.end(), [](const InputField& f) { return f.ok; });
}

void MainWindow::OnInputEdited(size_t index) {
    if (index >= inputs_.size()) return;
    InputField& field = inputs_[index];
    const std::wstring value = InputValue(field);
    if (!field.touched && value == Hello()["inputs"].array()[index]["value"].asWide()) return;  // the initial value, not an edit
    field.touched = true;
    if (fsui::UiChannel::Get().preview()) {
        // Builder preview: no bootstrapper to ask; only "required" is checked.
        field.ok = !(field.required && value.empty());
        field.error.Text(field.ok ? L"" : Str("inputs.required"));
        SetVisible(field.error, !field.ok);
        UpdateFooter();
        return;
    }
    // The bootstrapper checks (required, choices, pattern) exactly as it will when the install starts.
    field.ok = false;
    UpdateFooter();
    Value m;
    m.set("t", "checkInput");
    m.set("id", field.id);
    m.set("value", value);
    fsui::UiChannel::Get().Send(m);
}

void MainWindow::OnInputCheck(const Value& m) {
    for (auto& field : inputs_) {
        if (field.id != m["id"].asString()) continue;
        if (m["value"].asWide() != InputValue(field)) return;  // a reply for a value the field no longer shows
        field.ok = m["ok"].asBool();
        field.error.Text(m["message"].asWide());
        SetVisible(field.error, field.touched && !field.ok);
        UpdateFooter();
        return;
    }
}

void MainWindow::OnPathCheck(const Value& m) {
    if (m["path"].asWide() != pendingPath_) return;  // stale reply
    pathDirty_ = false;
    pathOk_ = m["ok"].asBool();
    if (pathOk_) installDir_ = m["normalized"].asWide().empty() ? pendingPath_ : m["normalized"].asWide();
    requiredBytes_ = m["requiredBytes"].asUint(requiredBytes_);
    if (const Value* v = SelectedVariant()) requiredBytes_ = (*v)["requiredBytes"].asUint(requiredBytes_);
    freeBytes_ = m["freeBytes"].asUint();
    WelcomeDirError().Message(m["message"].asWide());
    WelcomeDirError().IsOpen(!pathOk_);
    if (!pathOk_) installDir_ = pendingPath_;  // show what was chosen next to the error
    UpdateInfoLines();
    UpdateFooter();
}

void MainWindow::RequestPathCheck(const std::wstring& path) {
    pendingPath_ = path;
    pathDirty_ = true;
    UpdateFooter();
    if (fsui::UiChannel::Get().preview()) {
        pathDirty_ = false;
        pathOk_ = true;
        installDir_ = path;
        UpdateInfoLines();
        UpdateFooter();
        return;
    }
    Value m;
    m.set("t", "checkPath");
    m.set("path", path);
    m.set("scope", scope_);
    fsui::UiChannel::Get().Send(m);
}
void MainWindow::OnPeerLost() {
    if (closing_) return;
    Value done;
    done.set("result", "failed");
    done.set("code", static_cast<int>(14));
    done.set("codeName", "Internal");
    done.set("message", Str("error.peerLost"));
    done.set("retryable", false);
    OnDone(done);
}

void MainWindow::OnScopeChanged(IInspectable const&, SelectionChangedEventArgs const&) {
    const int index = ScopeRadios().SelectedIndex();
    if (index < 0) return;
    const std::wstring scope = index == 1 ? L"machine" : L"user";
    if (scope == scope_) return;
    scope_ = scope;
    // Follow the scope's default folder unless the user picked one explicitly.
    RequestPathCheck(userPickedPath_ ? installDir_ : Hello()["options"][scope == L"machine" ? "machineDir" : "userDir"].asWide());
}
void MainWindow::OnLicenseChanged(IInspectable const&, RoutedEventArgs const&) { UpdateFooter(); }

void MainWindow::OnLicenseEscape(Xaml::Input::KeyboardAccelerator const&, Xaml::Input::KeyboardAcceleratorInvokedEventArgs const& args) {
    // Reading (inline style, or a row's text): Esc goes back one level. On a license page in the flow (page style, or the
    // list / the text of the step style) Esc is Cancel, as everywhere else.
    if (!LicenseReadOnly()) return;
    args.Handled(true);
    LicenseBack();
}

bool MainWindow::LicenseListOn() const {
    if (!LicenseInline() && !LicenseStep()) return false;
    for (const auto& group : Hello()["ui"]["licenseList"]["groups"].array()) {
        if (!group["items"].array().empty()) return true;
    }
    return false;
}

const Value* MainWindow::LicenseItemAt(int index) const {
    int at = 0;
    for (const auto& group : Hello()["ui"]["licenseList"]["groups"].array()) {
        for (const auto& item : group["items"].array()) {
            if (at++ == index) return &item;
        }
    }
    return nullptr;
}

// "Name — role" with the name in semibold; the row's accessible name adds the license.
static std::wstring RowTitle(const Value& item) {
    std::wstring title = item["name"].asWide();
    if (const std::wstring role = item["role"].asWide(); !role.empty()) title += L" \u2014 " + role;
    return title;
}

// The list of ui.licenseList like the licenses page of an app: a title per group, a card with one row per component,
// thin lines between the rows, the note under the last card. The rows are buttons, so Tab, arrows, Enter and Space work.
void MainWindow::BuildLicenseList() {
    namespace Docs = winrt::Microsoft::UI::Xaml::Documents;
    int focused = -1;
    for (size_t i = 0; i < licenseRows_.size(); ++i) {
        if (licenseRows_[i].FocusState() != FocusState::Unfocused) focused = static_cast<int>(i);
    }
    licenseRows_.clear();
    LicenseListPanel().Children().Clear();
    if (!LicenseListOn()) return;

    const Style rowStyle = RootGrid().Resources().Lookup(box_value(L"LicenseRowStyle")).as<Style>();
    const auto text = [](double size, const wchar_t* brush) {
        TextBlock t;
        t.FontSize(size);
        t.TextWrapping(TextWrapping::Wrap);
        t.Foreground(ThemeBrush(brush));
        return t;
    };
    int index = 0;
    bool firstGroup = true;
    for (const auto& group : Hello()["ui"]["licenseList"]["groups"].array()) {
        const auto& items = group["items"].array();
        if (items.empty()) continue;
        StackPanel section;
        section.Spacing(8);
        section.Margin(Thickness{0, firstGroup ? 0.0 : 16.0, 0, 0});
        firstGroup = false;
        if (const std::wstring title = group["title"].asWide(); !title.empty()) {
            TextBlock heading;
            heading.Style(ThemeStyle(L"BodyStrongTextBlockStyle"));
            heading.FontSize(14);
            heading.Text(title);
            heading.TextWrapping(TextWrapping::Wrap);
            Automation::AutomationProperties::SetHeadingLevel(heading, Automation::Peers::AutomationHeadingLevel::Level2);
            section.Children().Append(heading);
        }
        Border card;
        card.Background(ThemeBrush(L"CardBackgroundFillColorDefaultBrush"));
        card.BorderBrush(ThemeBrush(L"CardStrokeColorDefaultBrush"));
        card.BorderThickness(Thickness{1, 1, 1, 1});
        card.CornerRadius(CornerRadius{4, 4, 4, 4});
        StackPanel rows;
        for (size_t k = 0; k < items.size(); ++k, ++index) {
            const Value& item = items[k];
            if (k > 0) {
                Border line;
                line.Height(1);
                line.Background(ThemeBrush(L"CardStrokeColorDefaultBrush"));
                rows.Children().Append(line);
            }
            Grid content;
            content.ColumnSpacing(12);
            ColumnDefinition left, right;
            left.Width(GridLength{1, GridUnitType::Star});
            right.Width(GridLength{1, GridUnitType::Auto});
            content.ColumnDefinitions().Append(left);
            content.ColumnDefinitions().Append(right);

            StackPanel lines;
            TextBlock title = text(13, L"TextFillColorPrimaryBrush");
            Docs::Run name;
            name.Text(item["name"].asWide());
            name.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            title.Inlines().Append(name);
            if (const std::wstring role = item["role"].asWide(); !role.empty()) {
                Docs::Run r;
                r.Text(L" \u2014 " + role);
                title.Inlines().Append(r);
            }
            lines.Children().Append(title);
            if (const std::wstring credit = item["credit"].asWide(); !credit.empty()) {
                TextBlock c = text(12, L"TextFillColorSecondaryBrush");
                c.Text(credit);
                lines.Children().Append(c);
            }
            content.Children().Append(lines);
            TextBlock license = text(12, L"TextFillColorPrimaryBrush");
            license.Text(item["license"].asWide() + L" \u203A");
            license.TextWrapping(TextWrapping::NoWrap);
            license.VerticalAlignment(VerticalAlignment::Top);
            Grid::SetColumn(license, 1);
            content.Children().Append(license);

            Button row;
            row.Style(rowStyle);
            row.Content(content);
            // Rounded like the card where the row touches its corners, so the hover fill stays inside.
            row.CornerRadius(CornerRadius{k == 0 ? 3.0 : 0.0, k == 0 ? 3.0 : 0.0, k + 1 == items.size() ? 3.0 : 0.0, k + 1 == items.size() ? 3.0 : 0.0});
            Automation::AutomationProperties::SetName(row, RowTitle(item) + L", " + item["license"].asWide());
            row.Click([this, index](auto&&, auto&&) { OpenLicenseRow(index); });
            rows.Children().Append(row);
            licenseRows_.push_back(row);
        }
        card.Child(rows);
        section.Children().Append(card);
        LicenseListPanel().Children().Append(section);
    }
    if (const Value& note = Hello()["ui"]["licenseList"]["note"]; note.isObject()) {
        StackPanel box;
        box.Spacing(2);
        box.Margin(Thickness{0, 14, 0, 0});
        if (const std::wstring title = note["title"].asWide(); !title.empty()) {
            TextBlock t = text(12, L"TextFillColorPrimaryBrush");
            t.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
            t.Text(title);
            box.Children().Append(t);
        }
        if (const std::wstring body = note["text"].asWide(); !body.empty()) {
            TextBlock t = text(12, L"TextFillColorSecondaryBrush");
            t.Text(body);
            box.Children().Append(t);
        }
        LicenseListPanel().Children().Append(box);
    }
    if (focused >= 0 && static_cast<size_t>(focused) < licenseRows_.size()) licenseRows_[static_cast<size_t>(focused)].Focus(FocusState::Programmatic);
}

// What the license page shows: the list (with ui.licenseList), the text of the opened row, or the one license.
void MainWindow::UpdateLicenseView() {
    const bool list = LicenseListOn();
    if (!list || !LicenseItemAt(licenseOpen_)) licenseOpen_ = -1;  // a language switch can change the rows
    const bool showList = list && licenseOpen_ < 0;
    SetVisible(LicenseListScroller(), showList);
    SetVisible(LicenseText(), !showList);
    // Only the page style has the box: inline and step accept the license by installing.
    SetVisible(LicenseAccept(), LicenseNeedsAccept());

    std::wstring heading = Str("license.title"), subtitle = Str(LicenseNeedsAccept() ? "license.subtitle" : "license.inlineSubtitle");
    if (const Value* item = LicenseItemAt(licenseOpen_); list && item) {
        heading = (*item)["name"].asWide();
        subtitle = (*item)["license"].asWide();
        if (const std::wstring role = (*item)["role"].asWide(); !role.empty()) subtitle += L" \u00B7 " + role;
        std::wstring crlf;  // the text box breaks lines at CR LF
        for (const wchar_t c : (*item)["text"].asWide()) {
            if (c == L'\n') crlf += L'\r';
            crlf += c;
        }
        LicenseText().Text(crlf);
    } else if (!showList) {
        LicenseText().Text(licenseBody_);
    }
    LicenseHeading().Text(heading);
    LicenseSubtitle().Text(subtitle);
    Automation::AutomationProperties::SetName(LicenseText(), heading);
}

void MainWindow::OpenLicenseRow(int index) {
    licenseOpen_ = index;
    licenseFocusRow_ = index;
    UpdateLicenseView();
    UpdateFooter();
    FocusLicense();
}

// The list: the row that was opened last (the first one on opening); a text: the back button.
void MainWindow::FocusLicense() {
    LicensePage().UpdateLayout();
    if (LicenseListOn() && licenseOpen_ < 0 && !licenseRows_.empty()) {
        const size_t row = std::min(static_cast<size_t>(std::max(licenseFocusRow_, 0)), licenseRows_.size() - 1);
        licenseRows_[row].Focus(FocusState::Programmatic);
        licenseRows_[row].StartBringIntoView();
    } else {
        BackButton().Focus(FocusState::Programmatic);
    }
}

void MainWindow::EnterLicense() {
    licenseOpen_ = -1;
    licenseFocusRow_ = 0;
    ShowPage(Page::License);
}

void MainWindow::LicenseBack() {
    if (LicenseListOn() && licenseOpen_ >= 0) {
        licenseOpen_ = -1;
        UpdateLicenseView();
        UpdateFooter();
        FocusLicense();
        return;
    }
    ShowPage(LicenseInline() ? licenseReturn_ : HasInputsPage() ? Page::Inputs : Page::Welcome);
}

void MainWindow::OnBrowseClick(IInspectable const&, RoutedEventArgs const&) {
    com_ptr<IFileOpenDialog> dialog;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put())))) return;
    DWORD flags = 0;
    dialog->GetOptions(&flags);
    dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    const std::wstring title = Str("options.browseTitle");
    dialog->SetTitle(title.c_str());
    if (FAILED(dialog->Show(hwnd_))) return;
    com_ptr<IShellItem> item;
    if (FAILED(dialog->GetResult(item.put()))) return;
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return;
    std::wstring chosen = path;
    ::CoTaskMemFree(path);
    // Picking a parent folder installs into "<parent>\<App name>", like other Windows installers.
    const std::wstring leaf = Hello()["options"]["dirLeaf"].asWide();
    if (!leaf.empty()) {
        if (!chosen.empty() && chosen.back() != L'\\') chosen.push_back(L'\\');
        chosen += leaf;
    }
    userPickedPath_ = true;
    RequestPathCheck(chosen);
}

void MainWindow::OnOpenFolderClick(IInspectable const&, RoutedEventArgs const&) {
    if (!installDir_.empty()) ::ShellExecuteW(hwnd_, L"open", installDir_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void MainWindow::OnViewLogClick(IInspectable const&, RoutedEventArgs const&) {
    if (!logPath_.empty()) ::ShellExecuteW(hwnd_, L"open", L"notepad.exe", (L"\"" + logPath_ + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

}  // namespace winrt::FluentSetupUI::implementation
