#pragma once

#include "MainWindow.g.h"

#include "Common/json.h"

#include <functional>

namespace winrt::FluentSetupUI::implementation {

enum class Page { Welcome, Inputs, License, Progress, Result };
enum class ResultKind { None, Success, Failed, Cancelled };

struct MainWindow : MainWindowT<MainWindow> {
    MainWindow();

    void OnPrimaryClick(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnSecondaryClick(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnCancelClick(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnBrowseClick(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnLinksSizeChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::SizeChangedEventArgs const& e);
    void OnOpenFolderClick(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnViewLogClick(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnUpdateClick(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnScopeChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
    void OnVariantChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
    void OnLanguageChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const&);
    void UpdateNotice();
    const fsetup::json::Value* SelectedVariant() const;
    void OnLicenseChanged(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);
    void OnLicenseEscape(winrt::Microsoft::UI::Xaml::Input::KeyboardAccelerator const&,
                         winrt::Microsoft::UI::Xaml::Input::KeyboardAcceleratorInvokedEventArgs const& args);
    void OnBackClick(winrt::Windows::Foundation::IInspectable const&, winrt::Microsoft::UI::Xaml::RoutedEventArgs const&);

private:
    // One field of the Settings page. `ok` is the bootstrapper's verdict for the value shown (false while a check of a
    // changed value is pending); errors appear once the user has changed the field.
    struct InputField {
        std::string id;
        std::string type;
        winrt::Microsoft::UI::Xaml::Controls::TextBox text{nullptr};
        winrt::Microsoft::UI::Xaml::Controls::PasswordBox password{nullptr};
        winrt::Microsoft::UI::Xaml::Controls::ComboBox combo{nullptr};
        winrt::Microsoft::UI::Xaml::Controls::Control control{nullptr};  // whichever of the three above is in use
        winrt::Microsoft::UI::Xaml::Controls::TextBlock description{nullptr};  // null without a description
        winrt::Microsoft::UI::Xaml::Controls::TextBlock error{nullptr};
        bool required = false;
        bool ok = true;
        bool touched = false;
    };

    void InitWindow();
    winrt::fire_and_forget LoadBanner(std::wstring path, int maxPixels);
    void BuildInputs();
    [[nodiscard]] std::wstring InputValue(const InputField& field) const;
    void OnInputEdited(size_t index);
    void OnInputCheck(const fsetup::json::Value& m);
    void OnUpdateCheck(const fsetup::json::Value& m);
    [[nodiscard]] bool InputsValid() const;
    [[nodiscard]] bool HasInputsPage() const;
    void StartRepair();
    void BeginProgress();
    winrt::fire_and_forget LoadIconFrame(std::wstring path, int pixels,
                                         std::function<void(winrt::Microsoft::UI::Xaml::Media::ImageSource const&)> apply);
    void ApplyHello();
    void ApplyHeaderTexts();
    void ApplyLicenseInline();
    void ApplyStaticText();
    void RefreshLanguageTexts();
    void RefreshLinkTexts();
    void UpdateInfoLines();
    // ui.languages: the first-page picker (install only, never in the Builder preview, which has no bootstrapper).
    [[nodiscard]] bool LanguagePickerOn() const;
    void FillLanguages();
    // A new hello after setLanguage: the texts of the live controls change in place, so nothing the user has chosen,
    // focused or hovered is touched; the controls are only rebuilt if the new hello needs different ones.
    void OnHelloChanged(fsetup::json::Value hello);

    // keepFocus: only refresh what the page shows; the focus stays where it is (a language switch on the first page).
    void ShowPage(Page page, bool keepFocus = false);
    void UpdateFooter();
    [[nodiscard]] bool HasOptions() const;
    [[nodiscard]] bool ShowsLicense() const;
    // ui.licenseStyle "inline": no license page in the flow; the first page links to the license instead.
    [[nodiscard]] bool LicenseInline() const;
    // ui.licenseStyle "step": the license is the second step of the install, without an accept box (Install accepts it).
    [[nodiscard]] bool LicenseStep() const;
    // A license page the flow goes through ("page" and "step" styles) before the install starts.
    [[nodiscard]] bool LicensePageInFlow() const { return ShowsLicense() && !LicenseInline(); }
    // Only the "page" style has the "I accept" box.
    [[nodiscard]] bool LicenseNeedsAccept() const { return LicensePageInFlow() && !LicenseStep(); }
    // Inline style, license page: only for reading. One button at the left of the bottom bar ("Back to setup", or "Back
    // to list" on a row's text); Install and Cancel are hidden there so it is clear the button closes the text, not the
    // installer.
    [[nodiscard]] bool ReadingLicense() const { return page_ == Page::License && LicenseInline(); }
    // ui.licenseList: the license page shows rows grouped like a list of open-source licenses; a row opens its text.
    [[nodiscard]] bool LicenseListOn() const;
    // A row's text is shown (inline or step style). Back to list is the only button there; Esc goes back to the list.
    [[nodiscard]] bool LicenseRowOpen() const { return page_ == Page::License && LicenseListOn() && licenseOpen_ >= 0; }
    // Install and Cancel are not offered: the page is only for reading.
    [[nodiscard]] bool LicenseReadOnly() const { return ReadingLicense() || LicenseRowOpen(); }
    [[nodiscard]] const fsetup::json::Value* LicenseItemAt(int index) const;  // rows are numbered across the groups
    void BuildLicenseList();
    void OpenLicenseRow(int index);
    // Heading, subtitle and text of the license page for what it shows: the list, one row's text, or the license.
    void UpdateLicenseView();
    void FocusLicense();
    // Enters the license step ("page" and "step" styles) from the page before it.
    void EnterLicense();
    // Back one level: a row's text -> the list -> the page the license was opened from (inline) or the page before the
    // license in the flow.
    void LicenseBack();
    void BuildLinks();
    // Puts the link buttons into rows that fit `width` (WinUI has no wrap panel).
    void LayoutLinks(double width);
    void OpenLink(size_t index);
    [[nodiscard]] bool LaunchOffered() const;
    [[nodiscard]] std::wstring PrimaryVerb() const;
    [[nodiscard]] bool NeedsElevation() const;
    void StartInstall();
    void Finish(bool launch);
    void RequestClose();
    winrt::fire_and_forget ConfirmCancel();

    void HandleMessage(fsetup::json::Value message);
    void OnProgress(const fsetup::json::Value& m);
    void OnDone(const fsetup::json::Value& m);
    void OnPathCheck(const fsetup::json::Value& m);
    void OnPeerLost();
    void RequestPathCheck(const std::wstring& path);
    winrt::fire_and_forget RunPreviewProgress();

    [[nodiscard]] std::wstring AppName() const;
    [[nodiscard]] bool IsUninstall() const;
    [[nodiscard]] bool IsModify() const;
    [[nodiscard]] bool IsInstall() const { return !IsUninstall() && !IsModify(); }
    [[nodiscard]] bool CanRepair() const;
    void UpdateSpaceText();

    HWND hwnd_ = nullptr;
    Page page_ = Page::Welcome;
    Page licenseReturn_ = Page::Welcome;  // inline license: the page "Back to setup" returns to
    std::wstring licenseBody_;            // the license text of the hello (ui.licenseText)
    int licenseOpen_ = -1;                // the row whose text is shown; -1 = the list (or the one text without a list)
    int licenseFocusRow_ = 0;             // the row that gets the focus when the list is shown
    std::vector<winrt::Microsoft::UI::Xaml::Controls::Button> licenseRows_;
    ResultKind result_ = ResultKind::None;
    bool cancellable_ = true;
    bool cancelRequested_ = false;
    bool canLaunch_ = false;
    bool retryable_ = true;
    bool pathOk_ = true;
    bool pathDirty_ = false;
    bool userPickedPath_ = false;
    bool readySent_ = false;
    bool closing_ = false;
    bool dialogOpen_ = false;
    bool repairing_ = false;  // the progress/result pages are about a repair (modify mode)
    bool operationStarted_ = false;  // the operation was started once (a retry after a failure keeps the language)
    bool populatingLanguage_ = false;  // FillLanguages is changing the picker's selection: not a user choice
    std::wstring requestedLanguage_;  // the last tag sent with setLanguage (the answer may still be on its way)
    std::string controlShape_;        // which choice/variant/input/link controls exist (ControlShape of the hello they were built from)
    std::vector<InputField> inputs_;
    std::vector<winrt::Microsoft::UI::Xaml::Controls::HyperlinkButton> linkButtons_;
    std::vector<double> linkWidths_;
    double linksWidth_ = -1;
    std::wstring scope_;
    std::string variant_;
    std::wstring logPath_;
    std::wstring installDir_;
    std::wstring pendingPath_;  // folder whose check is in flight
    uint64_t requiredBytes_ = 0;
    uint64_t freeBytes_ = 0;
    winrt::Microsoft::UI::Dispatching::DispatcherQueue dispatcher_{nullptr};
};

}  // namespace winrt::FluentSetupUI::implementation

namespace winrt::FluentSetupUI::factory_implementation {
struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow> {};
}  // namespace winrt::FluentSetupUI::factory_implementation
