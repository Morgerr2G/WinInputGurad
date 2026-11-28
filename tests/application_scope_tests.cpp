// Exercise controller configuration and scope transitions without starting its
// worker, focus hooks, tray, lease, or any external application. No input is sent.
#define YIG_APPLICATION_TESTS
#include "../src/app/main.cpp"
#include <iostream>

namespace {
int failures{}, checks{};
void require(bool value, const char* name) {
    ++checks;
    std::cout << (value ? "PASS " : "FAIL ") << name << '\n';
    if (!value) ++failures;
}
struct ApplicationChecks {
    static int run(const std::filesystem::path& root) {
        Application app;
        app.directory_ = root;
        std::wstring error;
        require(app.exclusion_path().filename() == L"WhiteListProcess.json", "process list uses the renamed configuration file");
        require(storage::ensure_exclusion_file(app.exclusion_path(), error), "first use creates the process exclusion file");
        const auto execute_path = root / L"data" / L"WhiteListExecute.json";
        auto write_execute = [&](std::string_view bytes) {
            std::ofstream output(execute_path, std::ios::binary | std::ios::trunc);
            output << bytes;
        };
        write_execute(R"({"version":1,"excluded_executables":[]})");
        app.refresh_exclusions(true);
        require(app.exclusions_ready_ && app.exclusions_.entries.empty(), "empty file enables default scope");

        // A message-only owner is sufficient for real hotkey registration. Use
        // an uncommon combination; never replace an existing registration.
        app.window_ = CreateWindowExW(0, L"STATIC", L"YinputGuard scope test", 0,
            0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        app.hotkey_ = std::make_unique<win32::Hotkey>(app.window_);
        app.settings_.modifiers = MOD_CONTROL | MOD_ALT | MOD_SHIFT;
        app.settings_.key = VK_F10;
        const win32::InputContext editor{app.window_, app.window_, nullptr, 0, 123, nullptr};
        auto editor_context = [&](std::wstring name) {
            app.update_context(editor, false, true);
            app.current_executable_ = L"C:\\Fixture\\" + name;
            app.current_application_ = std::move(name);
        };
        editor_context(L"PreviouslyUnknown.exe");
        require(app.allowed(), "a previously unknown desktop executable is included by default");
        require(app.sync_hotkey_scope(error) && app.hotkey_->registered(), "allowed active context registers its shortcut");
        app.policy_.choose(Mode::english);
        const auto operation = app.policy_.begin();
        require(operation.has_value(), "fixture starts an operation before the exclusion changes");

        auto before = storage::load_exclusions(app.exclusion_path());
        require(storage::save_exclusions(app.exclusion_path(), {{L"previouslyunknown.EXE"}}, error, before.bytes),
            "manual edit persists an exclusion");
        app.refresh_exclusions(true);
        require(!app.current_ && !app.active_context_ && !app.hotkey_->registered() && operation && !app.policy_.current(operation->token),
            "reload immediately releases the shortcut and invalidates old context and result tokens");
        editor_context(L"PreviouslyUnknown.exe");
        require(!app.allowed() && app.sync_hotkey_scope(error) && !app.hotkey_->registered(),
            "case-insensitive exclusion releases the shortcut");
        editor_context(L"ChatGPT.exe");
        require(app.allowed() && app.sync_hotkey_scope(error) && app.hotkey_->registered(),
            "returning to another included executable restores the shortcut");

        write_execute(R"({"version":1,"excluded_executables":["C:/Fixture/ChatGPT.exe"]})");
        app.refresh_exclusions(true);
        editor_context(L"ChatGPT.exe");
        require(!app.allowed() && app.sync_hotkey_scope(error) && !app.hotkey_->registered(),
            "an executable-path exclusion releases control of the selected executable");
        app.current_executable_ = L"D:\\Other\\ChatGPT.exe";
        require(app.allowed() && app.sync_hotkey_scope(error) && app.hotkey_->registered(),
            "the same executable name at a different path stays controlled");
        app.current_executable_ = L"c:\\fixture\\CHATGPT.EXE";
        require(!app.allowed() && app.sync_hotkey_scope(error) && !app.hotkey_->registered(),
            "executable paths match without case sensitivity");
        app.set_exclusion(L"ChatGPT.exe", true);
        app.set_exclusion(L"C:/Fixture/ChatGPT.exe", false, storage::ExclusionKind::executable);
        editor_context(L"ChatGPT.exe");
        require(!app.allowed(), "removing a path exclusion does not override a remaining process-name exclusion");
        app.set_exclusion(L"ChatGPT.exe", false);
        editor_context(L"ChatGPT.exe");
        require(app.allowed(), "removing the remaining process rule restores control");
        write_execute("{broken-path-list");
        app.refresh_exclusions(true);
        require(!app.exclusions_ready_ && !app.hotkey_->registered(), "invalid path-list JSON disables control even when process-list JSON is valid");
        write_execute(R"({"version":1,"excluded_executables":[]})");
        app.refresh_exclusions(true);
        editor_context(L"ChatGPT.exe");
        require(app.allowed() && app.sync_hotkey_scope(error) && app.hotkey_->registered(),
            "clearing the executable-path list restores the allowed context");
        app.current_executable_.clear();
        require(!app.allowed() && app.sync_hotkey_scope(error) && !app.hotkey_->registered(),
            "unavailable executable identity cannot bypass path filtering");
        editor_context(L"ChatGPT.exe");
        app.sync_hotkey_scope(error);

        app.update_context(editor, true);
        require(app.current_.has_value() && !app.active_context_ && !app.hotkey_->registered() && !app.policy_.begin(),
            "shell retains menu context but revokes hotkey and IME permission");
        require(app.sync_hotkey_scope(error) && !app.hotkey_->registered(),
            "shell scope cannot rebind using a retained editor");
        editor_context(L"ChatGPT.exe");
        require(app.active_context_ && app.sync_hotkey_scope(error) && app.hotkey_->registered(),
            "return from shell establishes a fresh active context");
        app.update_context(std::nullopt, false);
        require(!app.current_ && app.current_application_.empty() && !app.hotkey_->registered(),
            "unknown foreground immediately releases the shortcut");
        editor_context(L"ChatGPT.exe");
        app.sync_hotkey_scope(error);
        auto own = editor;
        own.process = GetCurrentProcessId();
        app.update_context(own, false);
        require(!app.current_ && !app.hotkey_->registered(),
            "controller UI immediately releases a previous application's shortcut");

        editor_context(L"ChatGPT.exe");
        app.sync_hotkey_scope(error);
        { std::ofstream output(app.exclusion_path(), std::ios::binary | std::ios::trunc); output << "{broken"; }
        app.refresh_exclusions(true);
        require(!app.exclusions_ready_ && !app.allowed() && !app.hotkey_->registered() && !app.policy_.begin(),
            "invalid manual JSON revokes control and shortcut instead of enabling everything");
        require(storage::save_exclusions(app.exclusion_path(), {}, error), "manual repair restores valid empty JSON");
        app.refresh_exclusions(true);
        editor_context(L"ChatGPT.exe");
        require(app.exclusions_ready_ && app.allowed() && app.sync_hotkey_scope(error) && app.hotkey_->registered(),
            "valid repair restores the default scope without restart");
        std::filesystem::remove(app.exclusion_path());
        app.refresh_exclusions(true);
        require(!app.exclusions_ready_ && !app.hotkey_->registered() && !std::filesystem::exists(app.exclusion_path()),
            "runtime deletion disables control without recreating an empty file");
        require(storage::save_exclusions(app.exclusion_path(), {}, error), "restore the missing process file for independent path-file deletion");
        app.refresh_exclusions(true);
        editor_context(L"ChatGPT.exe");
        app.sync_hotkey_scope(error);
        std::filesystem::remove(execute_path);
        app.refresh_exclusions(true);
        require(!app.exclusions_ready_ && !app.hotkey_->registered() && !std::filesystem::exists(execute_path),
            "runtime path-file deletion also disables control without recreating it");

        require(app.hotkey_->bind(app.settings_.modifiers, app.settings_.key, error), "prepare a committed shortcut before failed activation");
        require(!app.activate({}, error) && app.paused_ && !app.hotkey_->registered(),
            "activation without a controller lease leaves no registered shortcut");
        app.cleanup();

        Application conflict;
        conflict.directory_ = root / L"migration-conflict";
        require(storage::ensure_exclusion_file(conflict.exclusion_path(), error), "create a process-list fixture for a migration conflict");
        const auto legacy = conflict.directory_ / L"data" / L"whitelist.json";
        { std::ofstream output(legacy); output << R"({"version":1,"excluded_processes":["Legacy.exe"]})"; }
        conflict.refresh_exclusions(true);
        require(!conflict.exclusions_ready_ && !conflict.exclusions_prepared_, "migration conflict cannot be bypassed by normal config reload");
        std::filesystem::remove(legacy);
        conflict.refresh_exclusions(true);
        require(conflict.exclusions_ready_ && conflict.exclusions_prepared_, "resolving the migration conflict allows automatic recovery");
        std::cout << "RESULT " << checks - failures << " passed, " << failures << " failed\n";
        return failures ? 1 : 0;
    }
};
}
int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || !std::filesystem::path(argv[1]).is_absolute()) return 2;
    const auto root = std::filesystem::path(argv[1]) /
        (std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    return ApplicationChecks::run(root);
}
