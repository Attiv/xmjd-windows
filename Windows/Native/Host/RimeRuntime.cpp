#include "RimeRuntime.h"
#include "../Common/SchemeSource.h"
#include "../Common/CorrectionPreferences.h"
#include "../Common/Pipe.h"
#include "Version.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cwctype>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>
#include <objbase.h>
#include <windows.h>

namespace xmjd::win {
namespace {
constexpr int kRuntimeErrorPaths = 10;
constexpr int kRuntimeErrorResources = 11;
constexpr int kRuntimeErrorJournal = 12;
constexpr int kRuntimeErrorLibrary = 13;
constexpr int kRuntimeErrorLua = 14;
constexpr int kRuntimeErrorDeployment = 15;
constexpr int kRuntimeErrorSchema = 16;
constexpr int kRuntimeErrorSession = 17;

std::string trimAscii(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && (value[begin] == ' ' || value[begin] == '\t')) ++begin;
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r')) --end;
    return std::string(value.substr(begin, end - begin));
}

bool validSchemaId(std::string_view id) {
    if (id.empty() || id.size() > 64) return false;
    for (const unsigned char byte : id) {
        if (!(std::isalnum(byte) || byte == '.' || byte == '_' || byte == '-')) return false;
    }
    return true;
}

bool writeFile(const std::filesystem::path& path, std::string_view value) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = value.size() <= std::numeric_limits<DWORD>::max() &&
                    WriteFile(file, value.data(), static_cast<DWORD>(value.size()), &written, nullptr) &&
                    written == value.size() && FlushFileBuffers(file);
    CloseHandle(file);
    return ok;
}

std::optional<std::string> readSmallFile(const std::filesystem::path& path, std::size_t maximum = 1024) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
        static_cast<std::uint64_t>(size.QuadPart) > maximum) {
        CloseHandle(file);
        return std::nullopt;
    }
    std::string value(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    const bool ok = value.empty() || (ReadFile(file, value.data(), static_cast<DWORD>(value.size()), &read, nullptr) &&
                                      read == value.size());
    CloseHandle(file);
    if (!ok) return std::nullopt;
    return value;
}

bool writeJournal(const std::filesystem::path& journal, std::string_view phase,
                  std::string_view backupName) {
    const auto temporary = journal.wstring() + L".tmp";
    const std::string body = std::string(phase) + "\n" + std::string(backupName) + "\n";
    if (!writeFile(temporary, body)) return false;
    return MoveFileExW(temporary.c_str(), journal.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

bool hasFile(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec) && !ec;
}

bool hasDirectory(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_directory(path, ec) && !ec;
}

bool hasPublishedMarker(const std::filesystem::path& sharedDirectory) {
    return hasFile(sharedDirectory / L".xmjd-resource-ready");
}

std::string utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

// These are local state or compiled output, never scheme inputs. Limit the
// rule to the root so, for example, lua/zzc and OpenCC data are copied intact.
bool runtimeEntry(std::wstring_view name) {
    return name == L"installation.yaml" || name == L"user.yaml" || name == L"sync" ||
           name == L"backups" || name == L"trash" ||
           name.find(L".userdb") != name.npos || name.rfind(L"typing_stats.txt", 0) == 0 ||
           name.rfind(L"runtime_undo.tsv", 0) == 0;
}

bool zzcRuntimeFile(std::wstring_view name) {
    return name.rfind(L"runtime_ops", 0) == 0 || name.rfind(L"runtime_exact.tsv", 0) == 0 ||
           name.rfind(L"effective_state.tsv", 0) == 0 || name.rfind(L"cache_version", 0) == 0 ||
           name.rfind(L"zzc_reset_seen.tsv", 0) == 0;
}

enum class ResourceCopy { Complete, ExternalSource, RuntimeState };

bool copyResources(const std::filesystem::path& source, const std::filesystem::path& destination,
                   ResourceCopy mode = ResourceCopy::Complete) {
    std::error_code ec;
    if (!hasDirectory(source)) return false;
    std::filesystem::create_directories(destination, ec);
    if (ec) return false;

    for (std::filesystem::recursive_directory_iterator it(source, ec), end; it != end && !ec; it.increment(ec)) {
        if (mode != ResourceCopy::Complete && (!it.depth() ||
            (it.depth() == 1 && it->path().parent_path().filename() == L"zzc_state"))) {
            auto name = it->path().filename().wstring();
            std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return std::towlower(c); });
            const bool state = it.depth() ? zzcRuntimeFile(name) : runtimeEntry(name);
            const bool skip = mode == ResourceCopy::RuntimeState ? !state && (it.depth() || name != L"zzc_state") :
                state || (!it.depth() && (name == L"build" || name == L".git" || name == L"graphify-out"));
            if (skip) {
                it.disable_recursion_pending();
                continue;
            }
        }
        const auto status = it->symlink_status(ec);
        const auto attributes = GetFileAttributesW(it->path().c_str());
        if (ec || attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        const auto relative = it->path().lexically_relative(source);
        if (relative.empty() || relative.is_absolute()) return false;
        const auto target = destination / relative;
        if (std::filesystem::is_directory(status)) {
            std::filesystem::create_directories(target, ec);
        } else if (std::filesystem::is_regular_file(status)) {
            std::filesystem::create_directories(target.parent_path(), ec);
            if (!ec) std::filesystem::copy_file(it->path(), target, std::filesystem::copy_options::none, ec);
        } else {
            return false;
        }
        if (ec) return false;
    }
    return !ec;
}

std::filesystem::path externalProfile(const std::filesystem::path& root, const std::filesystem::path& source) {
    // Stable, filesystem-safe profile ID; path equality is case-insensitive on Windows.
    std::uint64_t hash = 14695981039346656037ull;
    for (const wchar_t c : source.native()) {
        hash ^= static_cast<std::uint64_t>(std::towlower(c));
        hash *= 1099511628211ull;
    }
    return root / L"UserData" / L"ExternalRime" / std::to_wstring(hash);
}

bool recoverExternalSnapshot(const std::filesystem::path& target) {
    const auto previous = target.parent_path() / L"Previous";
    std::error_code ec;
    // Recover the last completed snapshot if publication was interrupted.
    if (hasDirectory(previous)) {
        if (hasDirectory(target)) {
            std::filesystem::remove_all(previous, ec);
        } else {
            std::filesystem::rename(previous, target, ec);
        }
    }
    return !ec;
}

bool publishExternalSnapshot(const std::filesystem::path& next, const std::filesystem::path& target) {
    const auto previous = target.parent_path() / L"Previous";
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) return false;
    if (hasDirectory(target)) {
        if (!copyResources(target, next, ResourceCopy::RuntimeState)) return false;
        std::filesystem::rename(target, previous, ec);
        if (ec) return false;
    }
    std::filesystem::rename(next, target, ec);
    if (ec) {
        if (hasDirectory(previous)) std::filesystem::rename(previous, target, ec);
        return false;
    }
    return true;
}

bool publishExternalSource(const std::filesystem::path& source, const std::filesystem::path& target) {
    if (!recoverExternalSnapshot(target)) return false;
    const auto next = target.parent_path() / L"Incoming";
    std::error_code ec;
    std::filesystem::remove_all(next, ec);
    return !ec && copyResources(source, next, ResourceCopy::ExternalSource) && publishExternalSnapshot(next, target);
}

bool validateResourceTree(const std::filesystem::path& directory) {
    // A schema can load while a lazy Lua/OpenCC path is still missing. Reject
    // incomplete packages before publishing readiness, including on recovery.
    for (const auto* relative : {
             L"xmjd6.schema.yaml", L"default.yaml", L"default.custom.yaml", L"essay.txt",
             L"xmjd6.extended.dict.yaml", L"pinyin_simp.dict.yaml", L"liangfen.dict.yaml",
             L"symbols.yaml", L"lua/xmjd6/xmjd6_topup_processor.lua", L"lua/xmjd6/lazy_simplifier.lua",
             L"lua/xmjd6/dynamic_phrase.lua", L"lua/xmjd6/eng_quick.lua",
             L"opencc/s2t.json", L"opencc/t2s.json",
             L"opencc/STCharacters.ocd2", L"opencc/STPhrases.ocd2",
             L"opencc/TSCharacters.ocd2", L"opencc/TSPhrases.ocd2",
             L"opencc/Data/xmjd6_emoji_chars.lua", L"opencc/Data/xmjd6_emoji_phrases_index.lua",
             L"opencc/Data/xmjd6_mars_chars.lua", L"opencc/Data/xmjd6_tofu_chars.lua"}) {
        if (!hasFile(directory / relative)) return false;
    }
    for (const wchar_t shard : std::wstring_view(L"0123456789abcdef")) {
        const auto filename = std::wstring(L"xmjd6_emoji_phrases_") + shard + L".lua";
        if (!hasFile(directory / L"opencc" / L"Data" / filename)) return false;
    }
    return true;
}


std::wstring uniqueSuffix() {
    static std::atomic<std::uint64_t> counter{0};
    const std::uint64_t sequence = counter.fetch_add(1, std::memory_order_relaxed);
    return std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()) + L"-" +
           std::to_wstring(sequence);
}

bool parseJournal(const std::string& contents, std::string& phase, std::string& backupName) {
    const auto first = contents.find('\n');
    const auto second = first == std::string::npos ? first : contents.find('\n', first + 1);
    if (first == std::string::npos || second == std::string::npos || second + 1 != contents.size()) return false;
    phase = contents.substr(0, first);
    backupName = contents.substr(first + 1, second - first - 1);
    if (phase != "prepared" && phase != "old-moved" && phase != "new-moved") return false;
    if (!backupName.empty() && backupName != "-" &&
        (backupName.find_first_of("/\\:") != std::string::npos || backupName.rfind("ResourceRollback-", 0) != 0)) return false;
    return backupName == "-" || (!backupName.empty() && backupName.size() < 80);
}

std::string selectionLabel(const RimeContext& context, int index) {
    if (context.select_labels && context.select_labels[index]) return context.select_labels[index];
    if (context.menu.select_keys) {
        const std::string keys(context.menu.select_keys);
        std::size_t offset = 0;
        int current = 0;
        while (offset < keys.size()) {
            const unsigned char lead = static_cast<unsigned char>(keys[offset]);
            const std::size_t width = lead < 0x80 ? 1 : (lead < 0xE0 ? 2 : (lead < 0xF0 ? 3 : 4));
            if (current++ == index) return keys.substr(offset, std::min(width, keys.size() - offset));
            offset += std::min(width, keys.size() - offset);
        }
    }
    return std::to_string(index == 9 ? 0 : index + 1);
}

std::string takeCommit(RimeApi* api, RimeSessionId session) {
    if (!api || !api->get_commit || !api->free_commit) return {};
    RimeCommit commit{};
    RIME_STRUCT_INIT(RimeCommit, commit);
    const std::unique_ptr<RimeCommit, decltype(api->free_commit)> cleanup(&commit, api->free_commit);
    if (!api->get_commit(session, &commit)) return {};
    return commit.text ? commit.text : "";
}
} // namespace

bool detail::validExternalCompileJob(std::wstring_view name) noexcept {
    constexpr std::wstring_view prefix = L"ExternalCompile-";
    if (name.size() <= prefix.size() || name.size() > 80 || name.substr(0, prefix.size()) != prefix) return false;
    const auto suffix = name.substr(prefix.size());
    return std::all_of(suffix.begin(), suffix.end(), [](wchar_t c) { return c == L'-' || (c >= L'0' && c <= L'9'); });
}

bool detail::writeSettingsSchemaFile(const std::filesystem::path& path, std::string_view schema) {
    if (!validSchemaId(schema)) return false;
    const auto existing = readSmallFile(path, 64 * 1024);
    if (!existing && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;

    const std::string replacement = "schema=" + std::string(schema);
    const std::string contents = existing.value_or(std::string{});
    std::string updated;
    updated.reserve(contents.size() + replacement.size() + 1);
    bool wroteSchema = false;
    std::size_t offset = 0;
    while (offset < contents.size()) {
        const auto end = contents.find('\n', offset);
        const std::size_t lineEnd = end == std::string::npos ? contents.size() : end;
        const std::string_view line(contents.data() + offset, lineEnd - offset);
        const std::string trimmed = trimAscii(line);
        const auto equals = trimmed.find('=');
        if (equals != std::string::npos && trimAscii(std::string_view(trimmed).substr(0, equals)) == "schema") {
            if (!wroteSchema) {
                updated += replacement;
                if (end != std::string::npos) updated.push_back('\n');
                wroteSchema = true;
            }
        } else {
            updated.append(line);
            if (end != std::string::npos) updated.push_back('\n');
        }
        if (end == std::string::npos) break;
        offset = end + 1;
    }
    if (!wroteSchema) {
        if (!updated.empty() && updated.back() != '\n') updated.push_back('\n');
        updated += replacement + "\n";
    }

    const auto temporary = path.wstring() + L".tmp";
    if (!writeFile(temporary, updated)) return false;
    return MoveFileExW(temporary.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

RimeRuntime::RimeRuntime(std::filesystem::path executableDirectory, std::filesystem::path dataDirectory)
    : executableDirectory_(std::move(executableDirectory)), rootDirectory_(std::move(dataDirectory)) {}

RimeRuntime::~RimeRuntime() {
    stopRime();
    if (library_) FreeLibrary(library_);
}

void RimeRuntime::stopRime() noexcept {
    ready_ = false;
    correctionSchemas_.clear();
    sentenceOnlySchemas_.clear();
    if (api_) {
        for (auto& entry : sessions_) {
            if (entry.second.id) api_->destroy_session(entry.second.id);
        }
        sessions_.clear();
        if (initialized_) api_->finalize();
    }
    initialized_ = false;
}

bool RimeRuntime::initialize(bool explicitDeploy, int& errorCode) {
    return initializeImpl(explicitDeploy, false, errorCode);
}

bool RimeRuntime::initializeImpl(bool explicitDeploy, bool preparedExternal, int& errorCode) {
    errorCode = 0;
    try {
        if (!rootDirectory_.is_absolute()) {
            errorCode = kRuntimeErrorPaths;
            return false;
        }
        sharedDirectory_ = rootDirectory_ / L"SharedData" / L"Rime";
        userDirectory_ = rootDirectory_ / L"UserData" / L"Rime";
        stagingDirectory_ = rootDirectory_ / L"Staging";
        backupDirectory_ = rootDirectory_ / L"Backups";
        const auto logDirectory = rootDirectory_ / L"Logs";
        const auto deployMarker = stagingDirectory_ / L".xmjd-deploy-pending";
        const bool settingsDeployPending = hasFile(deployMarker);
        std::error_code ec;
        const auto configuredSource = readSettingsValue("scheme_source");
        std::filesystem::path externalSource;
        std::filesystem::path externalReadyMarker;
        bool reuseExternalBuild = false;
        usingExternalSource_ = !configuredSource.empty();
        const bool unavailableSource = usingExternalSource_ && !resolveSchemeSource(configuredSource, externalSource);
        if (unavailableSource) {
            // Startup must stay usable even when the previously selected directory
            // was moved or disconnected. Explicit deployments must still fail
            // rather than claim that an unusable external scheme was applied.
            if (explicitDeploy || preparedExternal) { errorCode = kRuntimeErrorResources; return false; }
            usingExternalSource_ = false;
        }
        if (usingExternalSource_) {
            // Both Rime's custom patch resolver and scheme Lua that calls
            // get_user_data_dir() must see the selected source, not the built-in profile.
            userDirectory_ = externalProfile(rootDirectory_, externalSource) / L"Rime";
            const auto build = userDirectory_ / L"build";
            externalReadyMarker = build / L".xmjd-external-ready";
            reuseExternalBuild = !explicitDeploy && (preparedExternal || !settingsDeployPending) &&
                readSmallFile(externalReadyMarker) == std::optional<std::string>(XMJD_VERSION_STRING) &&
                hasFile(build / L"default.yaml");
            if (preparedExternal && !reuseExternalBuild) {
                errorCode = kRuntimeErrorDeployment;
                return false;
            }
            if (!reuseExternalBuild && !publishExternalSource(externalSource, userDirectory_)) {
                errorCode = kRuntimeErrorResources;
                return false;
            }
            sharedDirectory_ = userDirectory_;
        }
        compiledDirectory_ = usingExternalSource_ ? userDirectory_ / L"build" : stagingDirectory_ / L"Rime";
        for (const auto& directory : {sharedDirectory_.parent_path(), userDirectory_,
                                      stagingDirectory_, backupDirectory_, logDirectory}) {
            std::filesystem::create_directories(directory, ec);
            if (ec) {
                errorCode = kRuntimeErrorPaths;
                return false;
            }
        }
        sharedDirectoryUtf8_ = utf8(sharedDirectory_);
        userDirectoryUtf8_ = utf8(userDirectory_);
        stagingDirectoryUtf8_ = utf8(compiledDirectory_);
        logDirectoryUtf8_ = utf8(logDirectory);
        std::filesystem::create_directories(compiledDirectory_, ec);
        if (ec) { errorCode = kRuntimeErrorPaths; return false; }
        const auto journal = stagingDirectory_ / L"resource-deploy.journal";
        bool recoveredInitialDeploy = false;
        bool pendingInitialDeploy = false;
        if (usingExternalSource_) {
            pendingInitialDeploy = !reuseExternalBuild;
        } else {
            if (!hasFile(journal) && !hasFile(stagingDirectory_ / L".xmjd-resource-pending") &&
                hasDirectory(sharedDirectory_) && !hasPublishedMarker(sharedDirectory_)) {
                errorCode = kRuntimeErrorResources;
                return false;
            }
            if (ec || !recoverResourceJournal(recoveredInitialDeploy, errorCode)) {
                if (!errorCode) errorCode = kRuntimeErrorJournal;
                return false;
            }
            pendingInitialDeploy = recoveredInitialDeploy ||
                hasFile(stagingDirectory_ / L".xmjd-resource-pending") || settingsDeployPending;
            if (!publishResources(explicitDeploy, pendingInitialDeploy, errorCode)) return false;
        }
        if (!api_ && !loadLibrary(errorCode)) return false;

        RIME_STRUCT_INIT(RimeTraits, traits_);
        traits_.shared_data_dir = sharedDirectoryUtf8_.c_str();
        traits_.user_data_dir = userDirectoryUtf8_.c_str();
        traits_.distribution_name = distributionName_.c_str();
        traits_.distribution_code_name = distributionCodeName_.c_str();
        traits_.distribution_version = XMJD_VERSION_STRING;
        traits_.app_name = appName_.c_str();
        traits_.min_log_level = 2;
        traits_.log_dir = logDirectoryUtf8_.c_str();
        traits_.staging_dir = stagingDirectoryUtf8_.c_str();
        api_->setup(&traits_);
        api_->initialize(&traits_);
        initialized_ = true;

        if (!api_->find_module || api_->find_module("lua") == nullptr) {
            errorCode = kRuntimeErrorLua;
            return false;
        }
        if (pendingInitialDeploy || explicitDeploy) {
            if (!runDeployment(errorCode)) return false;
        }
        prepareCorrection();
        if (!validateSchemas(errorCode) || !loadSelectedSchema()) {
            if (reuseExternalBuild && !preparedExternal) {
                stopRime();
                return initialize(true, errorCode);
            }
            if (!errorCode) errorCode = kRuntimeErrorSchema;
            return false;
        }
        if (pendingInitialDeploy) {
            if (usingExternalSource_) {
                // Only a successfully compiled and validated local snapshot may be reused.
                // The source directory's build tree is never imported.
                (void)writeFile(externalReadyMarker, XMJD_VERSION_STRING);
            }
            if (!usingExternalSource_ && !writeFile(sharedDirectory_ / L".xmjd-resource-ready", "xmjd6\n")) {
                errorCode = kRuntimeErrorResources;
                return false;
            }
            if (!usingExternalSource_ && !DeleteFileW((stagingDirectory_ / L".xmjd-resource-pending").c_str()) &&
                GetLastError() != ERROR_FILE_NOT_FOUND) {
                errorCode = kRuntimeErrorJournal;
                return false;
            }
            if (!usingExternalSource_ && hasFile(journal) && !DeleteFileW(journal.c_str())) {
                errorCode = kRuntimeErrorJournal;
                return false;
            }
            std::error_code cleanupError;
            if (!usingExternalSource_) std::filesystem::remove_all(stagingDirectory_ / L"ResourceDeploy", cleanupError);
            if (cleanupError) {
                errorCode = kRuntimeErrorResources;
                return false;
            }
            // Best effort: a leftover marker only causes one extra deployment.
            DeleteFileW(deployMarker.c_str());
        }
        if (preparedExternal) DeleteFileW(deployMarker.c_str());
        if (pendingInitialDeploy || explicitDeploy || preparedExternal || !probeUpToDate()) writeEngineProbe();
        ready_ = true;
        return true;
    } catch (const std::filesystem::filesystem_error&) {
        errorCode = kRuntimeErrorPaths;
        return false;
    } catch (...) {
        errorCode = kRuntimeErrorResources;
        return false;
    }
}

bool RimeRuntime::recoverResourceJournal(bool& pendingInitialDeploy, int& errorCode) {
    pendingInitialDeploy = false;
    const auto journal = stagingDirectory_ / L"resource-deploy.journal";
    if (!hasFile(journal)) {
        std::error_code cleanupError;
        std::filesystem::remove_all(stagingDirectory_ / L"ResourceDeploy", cleanupError);
        return !cleanupError;
    }
    const auto contents = readSmallFile(journal);
    std::string phase, backupName;
    if (!contents || !parseJournal(*contents, phase, backupName)) {
        errorCode = kRuntimeErrorJournal;
        return false;
    }

    const auto transaction = stagingDirectory_ / L"ResourceDeploy";
    const auto backup = backupName == "-" ? std::filesystem::path{} : backupDirectory_ / widen(backupName);
    const bool backupExists = !backup.empty() && hasDirectory(backup);
    const bool targetExists = hasDirectory(sharedDirectory_);
    std::error_code ec;

    if (phase == "prepared" && !backupExists) {
        std::filesystem::remove(journal, ec);
        if (ec) { errorCode = kRuntimeErrorJournal; return false; }
        std::filesystem::remove_all(transaction, ec);
        if (targetExists && !hasPublishedMarker(sharedDirectory_)) {
            errorCode = kRuntimeErrorJournal;
            return false;
        }
        pendingInitialDeploy = !targetExists;
        if (pendingInitialDeploy && !writeFile(stagingDirectory_ / L".xmjd-resource-pending", "pending\\n")) {
            errorCode = kRuntimeErrorJournal;
            return false;
        }
        return !ec;
    }

    if (phase == "new-moved" && validateResourceTree(sharedDirectory_)) {
        // Publication finished before deployment failed or was interrupted.
        // Keep the complete tree and resume maintenance; do not recopy it on
        // every activation or discard data that a Lua module may have written.
        if (!writeFile(stagingDirectory_ / L".xmjd-resource-pending", "pending\n")) {
            errorCode = kRuntimeErrorJournal;
            return false;
        }
        // The published tree may have replaced an older built-in bundle.
        std::filesystem::remove_all(compiledDirectory_, ec);
        if (!ec) std::filesystem::create_directories(compiledDirectory_, ec);
        if (ec) { errorCode = kRuntimeErrorJournal; return false; }
        std::filesystem::remove(journal, ec);
        if (ec) { errorCode = kRuntimeErrorJournal; return false; }
        std::filesystem::remove_all(transaction, ec);
        pendingInitialDeploy = true;
        return !ec;
    }

    if (targetExists) {
        const auto interrupted = stagingDirectory_ / (L"InterruptedResources-" + uniqueSuffix());
        std::filesystem::rename(sharedDirectory_, interrupted, ec);
        if (ec) { errorCode = kRuntimeErrorJournal; return false; }
    }
    if (backupExists) {
        std::filesystem::rename(backup, sharedDirectory_, ec);
        if (ec) { errorCode = kRuntimeErrorJournal; return false; }
    } else if (backupName != "-") {
        errorCode = kRuntimeErrorJournal;
        return false;
    }
    std::filesystem::remove(journal, ec);
    if (ec) { errorCode = kRuntimeErrorJournal; return false; }
    std::filesystem::remove_all(transaction, ec);
    pendingInitialDeploy = !hasDirectory(sharedDirectory_);
    if (pendingInitialDeploy && !writeFile(stagingDirectory_ / L".xmjd-resource-pending", "pending\\n")) {
        errorCode = kRuntimeErrorJournal;
        return false;
    }
    if (ec) { errorCode = kRuntimeErrorJournal; return false; }
    return true;
}

bool RimeRuntime::publishResources(bool explicitDeploy, bool& pendingInitialDeploy, int& errorCode) {
    const auto source = executableDirectory_ / L"Resources" / L"Rime";
    const auto bundleId = readSmallFile(source / L".xmjd-bundle-sha256", 64);
    if (!bundleId || bundleId->size() != 64) { errorCode = kRuntimeErrorResources; return false; }
    const bool replacing = hasDirectory(sharedDirectory_);
    if (replacing) {
        if (!hasPublishedMarker(sharedDirectory_) && !pendingInitialDeploy) {
            errorCode = kRuntimeErrorResources;
            return false;
        }
        if (readSmallFile(sharedDirectory_ / L".xmjd-bundle-sha256", 64) == bundleId && validateResourceTree(sharedDirectory_)) {
            if (explicitDeploy) pendingInitialDeploy = true;
            return true;
        }
    }
    if (!hasDirectory(source)) { errorCode = kRuntimeErrorResources; return false; }
    pendingInitialDeploy = true;

    if (!validateResourceTree(source)) {
        errorCode = kRuntimeErrorResources;
        return false;
    }
    const auto transaction = stagingDirectory_ / L"ResourceDeploy";
    const auto incoming = transaction / L"Incoming";
    std::error_code ec;
    if (hasDirectory(transaction)) {
        errorCode = kRuntimeErrorJournal;
        return false;
    }
    if (!std::filesystem::create_directories(transaction, ec) || ec || !copyResources(source, incoming) ||
        !validateResourceTree(incoming)) {
        std::filesystem::remove_all(transaction, ec);
        errorCode = kRuntimeErrorResources;
        return false;
    }

    const std::string backupName = replacing ? "ResourceRollback-" + utf8(uniqueSuffix()) : "-";
    const auto journal = stagingDirectory_ / L"resource-deploy.journal";
    if (!writeJournal(journal, "prepared", backupName)) {
        errorCode = kRuntimeErrorJournal;
        return false;
    }
    if (backupName != "-") {
        std::filesystem::rename(sharedDirectory_, backupDirectory_ / widen(backupName), ec);
        if (ec) { errorCode = kRuntimeErrorResources; return false; }
    }
    if (!writeJournal(journal, "old-moved", backupName)) { errorCode = kRuntimeErrorJournal; return false; }
    std::filesystem::rename(incoming, sharedDirectory_, ec);
    if (ec) { errorCode = kRuntimeErrorResources; return false; }
    if (!writeJournal(journal, "new-moved", backupName)) { errorCode = kRuntimeErrorJournal; return false; }
    if (replacing) {
        std::filesystem::remove_all(compiledDirectory_, ec);
        if (!ec) std::filesystem::create_directories(compiledDirectory_, ec);
        if (ec) { errorCode = kRuntimeErrorResources; return false; }
    }
    pendingInitialDeploy = true;
    std::filesystem::remove_all(transaction, ec);
    if (ec) { errorCode = kRuntimeErrorResources; return false; }
    return true;
}

bool RimeRuntime::loadLibrary(int& errorCode) {
    const auto path = executableDirectory_ / L"rime.dll";
    library_ = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!library_) { errorCode = kRuntimeErrorLibrary; return false; }
    using GetApi = RimeApi* (__cdecl*)();
    auto getApi = reinterpret_cast<GetApi>(GetProcAddress(library_, "rime_get_api"));
    if (!getApi) { errorCode = kRuntimeErrorLibrary; return false; }
    RimeApi* candidate = getApi();
    if (!candidate || !RIME_API_AVAILABLE(candidate, select_candidate_on_current_page) ||
        !candidate->setup || !candidate->initialize || !candidate->finalize ||
        !candidate->create_session || !candidate->destroy_session || !candidate->process_key || !candidate->get_context ||
        !candidate->free_context || !candidate->get_status || !candidate->free_status || !candidate->get_schema_list ||
        !candidate->free_schema_list || !candidate->select_schema || !candidate->find_session || !candidate->find_module ||
        !candidate->get_input || !candidate->commit_composition || !candidate->clear_composition || !candidate->get_commit ||
        !candidate->free_commit) {
        errorCode = kRuntimeErrorLibrary;
        return false;
    }
    api_ = candidate;
    return true;
}

bool RimeRuntime::runDeployment(int& errorCode) {
    if (!api_->start_maintenance || !api_->join_maintenance_thread || !api_->is_maintenance_mode) {
        errorCode = kRuntimeErrorDeployment;
        return false;
    }
    if (api_->is_maintenance_mode()) { errorCode = kRuntimeErrorDeployment; return false; }
    const bool started = api_->start_maintenance(1) != 0;
    api_->join_maintenance_thread();
    if (!started || api_->is_maintenance_mode()) { errorCode = kRuntimeErrorDeployment; return false; }
    return true;
}

std::vector<std::pair<std::string, std::string>> RimeRuntime::schemaList() {
    std::vector<std::pair<std::string, std::string>> result;
    if (!api_ || !api_->get_schema_list || !api_->free_schema_list) return result;
    RimeSchemaList list{};
    const std::unique_ptr<RimeSchemaList, decltype(api_->free_schema_list)> cleanup(&list, api_->free_schema_list);
    if (!api_->get_schema_list(&list)) return result;
    for (std::size_t i = 0; i < list.size; ++i) {
        const auto& item = list.list[i];
        if (item.schema_id && item.name) result.emplace_back(item.schema_id, item.name);
    }
    return result;
}

bool RimeRuntime::validateSchemas(int& errorCode) {
    const auto schemas = schemaList();
    if (schemas.empty() || (!usingExternalSource_ &&
        std::none_of(schemas.begin(), schemas.end(), [](const auto& item) { return item.first == "xmjd6"; }))) {
        errorCode = kRuntimeErrorSchema;
        return false;
    }
    const RimeSessionId probe = api_->create_session();
    if (!probe) { errorCode = kRuntimeErrorSession; return false; }
    // Only the main built-in schema (in built-in mode) and the active
    // selection are required; optional broken schemas are logged.
    const std::string selected = readSettingsSchema();
    bool valid = true, healthy = false;
    std::vector<std::string> skipped;
    for (const auto& schema : schemas) {
        if (api_->select_schema(probe, schema.first.c_str()) && sessionHealthy(probe, schema.first.c_str())) {
            healthy = true;
            continue;
        }
        if ((!usingExternalSource_ && schema.first == "xmjd6") || schema.first == selected) {
            valid = false;
            break;
        }
        skipped.push_back(schema.first);
    }
    api_->destroy_session(probe);
    if (!skipped.empty()) {
        std::error_code logEc;
        const auto logDirectory = rootDirectory_ / L"Logs";
        std::filesystem::create_directories(logDirectory, logEc);
        if (!logEc) {
            std::ofstream stream(logDirectory / L"schema-skipped.log", std::ios::binary | std::ios::app);
            if (stream) {
                for (const auto& id : skipped) stream << id << '\n';
            }
        }
    }
    if (!valid || !healthy) errorCode = kRuntimeErrorSchema;
    return valid && healthy;
}

std::filesystem::path RimeRuntime::settingsPath() const {
    return rootDirectory_ / L"settings.ini";
}

std::string RimeRuntime::readSettingsValue(std::string_view key) const {
    const auto contents = readSmallFile(settingsPath(), 64 * 1024);
    if (!contents) return {};
    std::size_t offset = 0;
    while (offset < contents->size()) {
        const auto end = contents->find('\n', offset);
        const auto line = trimAscii(std::string_view(*contents).substr(
            offset, end == std::string::npos ? std::string::npos : end - offset));
        const auto equals = line.find('=');
        if (equals == key.size() && line.compare(0, key.size(), key) == 0) {
            return trimAscii(std::string_view(line).substr(equals + 1));
        }
        if (end == std::string::npos) break;
        offset = end + 1;
    }
    return {};
}

bool RimeRuntime::resolveSchemeSource(std::string_view configured, std::filesystem::path& resolved) const {
    const auto source = resolveExternalSchemeSource(widen(configured), rootDirectory_);
    if (!source) return false;
    resolved = source->path;
    return true;
}

std::string RimeRuntime::readSettingsSchema() const {
    const std::string value = readSettingsValue("schema");
    return validSchemaId(value) ? value : std::string{};
}

bool RimeRuntime::writeSettingsSchema(const std::string& schema) {
    return detail::writeSettingsSchemaFile(settingsPath(), schema);
}

bool RimeRuntime::loadSelectedSchema() {
    const auto schemas = schemaList();
    if (schemas.empty()) return false;
    const std::string desired = readSettingsSchema();
    const auto requested = std::find_if(schemas.begin(), schemas.end(),
        [&](const auto& item) { return item.first == desired; });
    if (requested != schemas.end()) {
        selectedSchema_ = requested->first;
        return true;
    }
    const auto main = std::find_if(schemas.begin(), schemas.end(),
        [](const auto& item) { return item.first == "xmjd6"; });
    selectedSchema_ = main != schemas.end() ? main->first : schemas.front().first;
    return true;
}

void RimeRuntime::rememberSessionSchema(RimeSessionId session) {
    if (!api_ || !api_->get_status || !api_->free_status || session == 0) return;
    RimeStatus status{};
    RIME_STRUCT_INIT(RimeStatus, status);
    const std::unique_ptr<RimeStatus, decltype(api_->free_status)> cleanup(&status, api_->free_status);
    if (!api_->get_status(session, &status) || !status.schema_id) return;
    const std::string schema(status.schema_id);
    if (!validSchemaId(schema) || schema == selectedSchema_) return;
    selectedSchema_ = schema;
    writeSettingsSchema(schema);
}

bool RimeRuntime::sessionHealthy(RimeSessionId session, const char* expectedSchema) {
    RimeStatus status{};
    RIME_STRUCT_INIT(RimeStatus, status);
    const std::unique_ptr<RimeStatus, decltype(api_->free_status)> cleanup(&status, api_->free_status);
    if (!api_->get_status(session, &status)) return false;
    return !status.is_disabled && status.schema_id && status.schema_id[0] &&
           (!expectedSchema || std::string_view(status.schema_id) == expectedSchema);
}

bool RimeRuntime::prepareExternalCompile(ExternalCompileJob& job, int& errorCode) const {
    errorCode = 0;
    job.configuredSource = readSettingsValue("scheme_source");
    if (job.configuredSource.empty()) return true;
    job.schema = readSettingsSchema();
    if (!resolveSchemeSource(job.configuredSource, job.source) ||
        !recoverExternalSnapshot(externalProfile(rootDirectory_, job.source) / L"Rime")) {
        errorCode = kRuntimeErrorResources;
        return false;
    }
    const auto workspace = rootDirectory_ / L"Staging" / (L"ExternalCompile-" + uniqueSuffix());
    std::error_code ec;
    if (!std::filesystem::create_directory(workspace, ec)) {
        errorCode = kRuntimeErrorPaths;
        return false;
    }
    job.directory = workspace; // The caller owns cleanup even if writing the job fails.
    if (!writeFile(workspace / L"settings.ini", "schema=" + job.schema + "\nscheme_source=" + utf8(job.source) + "\n")) {
        errorCode = kRuntimeErrorPaths;
        return false;
    }
    return true;
}

// Runs in the compiler process, with its own librime globals and data root.
bool RimeRuntime::compileExternal(int& errorCode) {
    if (readSettingsValue("scheme_source").empty()) {
        errorCode = kRuntimeErrorResources;
        return false;
    }
    if (!initialize(true, errorCode)) return false;
    stopRime();
    const auto prepared = rootDirectory_ / L"Prepared";
    if (!copyResources(userDirectory_, prepared, ResourceCopy::ExternalSource) ||
        !copyResources(compiledDirectory_, prepared / L"build")) {
        errorCode = kRuntimeErrorResources;
        return false;
    }
    return true;
}

bool RimeRuntime::activateExternalCompile(const ExternalCompileJob& job, bool& resetSessions, int& errorCode) {
    resetSessions = false;
    const auto snapshot = job.directory / L"Prepared";
    std::filesystem::path currentSource;
    if (readSettingsValue("scheme_source") != job.configuredSource || readSettingsSchema() != job.schema ||
        !resolveSchemeSource(job.configuredSource, currentSource) || currentSource != job.source ||
        readSmallFile(snapshot / L"build" / L".xmjd-external-ready") != std::optional<std::string>(XMJD_VERSION_STRING)) {
        errorCode = kRuntimeErrorDeployment;
        return false;
    }
    // Only switch now: preserve the active profile's latest user state after its
    // database handles have closed, then open the precompiled snapshot.
    stopRime();
    resetSessions = true;
    if (!publishExternalSnapshot(snapshot, externalProfile(rootDirectory_, job.source) / L"Rime")) {
        errorCode = kRuntimeErrorResources;
        return false;
    }
    return initializeImpl(false, true, errorCode);
}

bool RimeRuntime::redeploy(int& errorCode) {
    errorCode = 0;
    if (usingExternalSource_ || !readSettingsValue("scheme_source").empty()) {
        stopRime();
        return initialize(true, errorCode);
    }
    if (!initialized_ || !api_) {
        errorCode = kRuntimeErrorDeployment;
        return false;
    }
    ready_ = false;
    for (auto& entry : sessions_) {
        if (entry.second.id) api_->destroy_session(entry.second.id);
    }
    sessions_.clear();
    if (!runDeployment(errorCode)) return false;
    prepareCorrection();
    if (!validateSchemas(errorCode)) return false;
    if (!loadSelectedSchema()) {
        errorCode = kRuntimeErrorSchema;
        return false;
    }
    DeleteFileW((stagingDirectory_ / L".xmjd-deploy-pending").c_str());
    writeEngineProbe();
    ready_ = true;
    return true;
}

bool RimeRuntime::ready() const { return ready_; }

std::uint64_t RimeRuntime::createSession() {
    if (!ready_ || !api_) return 0;
    const RimeSessionId id = api_->create_session();
    if (!id || selectedSchema_.empty() || !api_->select_schema(id, selectedSchema_.c_str()) ||
        !sessionHealthy(id, selectedSchema_.c_str())) {
        if (id) api_->destroy_session(id);
        return 0;
    }
    const std::uint64_t key = nextSession_++;
    if (key == 0 || nextSession_ == 0) {
        api_->destroy_session(id);
        return 0;
    }
    try {
        sessions_.emplace(key, Session{id, {}});
    } catch (...) {
        api_->destroy_session(id);
        throw;
    }
    return key;
}

RimeRuntime::Session* RimeRuntime::findSession(std::uint64_t session) {
    const auto found = sessions_.find(session);
    return found == sessions_.end() ? nullptr : &found->second;
}

void RimeRuntime::destroySession(std::uint64_t session) {
    const auto found = sessions_.find(session);
    if (found == sessions_.end()) return;
    if (found->second.id) {
        // F4 switcher changes only the live session. Persist that choice so a
        // new field or application keeps the user's scheme.
        rememberSessionSchema(found->second.id);
        api_->destroy_session(found->second.id);
    }
    sessions_.erase(found);
}

bool RimeRuntime::processKey(std::uint64_t session, std::uint32_t key, std::uint32_t modifiers) {
    auto* state = findSession(session);
    if (!ready_ || !state || key > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) return false;
    if (!api_->find_session(state->id)) return false;
    if ((modifiers & kShiftTapMask) != 0) {
        constexpr std::uint32_t shift = 1u << 0;
        constexpr std::uint32_t capsLock = 1u << 1;
        if ((key != kLeftShiftKey && key != kRightShiftKey) || (modifiers & ~(kShiftTapMask | capsLock))) return false;
        const auto lock = modifiers & capsLock;
        // Preserve each scheme's Shift binding and commit behavior. Routing both
        // edges together avoids timing a physical gesture across IPC callbacks.
        (void)api_->process_key(state->id, static_cast<int>(key), static_cast<int>(lock | shift));
        modifiers = lock | kReleaseMask;
    }
    const bool handled = api_->process_key(state->id, static_cast<int>(key), static_cast<int>(modifiers)) != 0;
    return handled && api_->find_session(state->id);
}

bool RimeRuntime::selectCandidate(std::uint64_t session, std::uint32_t pageIndex) {
    auto* state = findSession(session);
    if (!ready_ || !state || pageIndex >= kMaxCandidates || !api_->find_session(state->id)) return false;
    const bool selected = api_->select_candidate_on_current_page(state->id, pageIndex) != 0;
    if (selected) cancelDelayedCorrection(*state);
    return selected;
}

void RimeRuntime::finalize(std::uint64_t session, bool convert) {
    auto* state = findSession(session);
    if (!ready_ || !state || !api_->find_session(state->id)) return;
    const char* input = api_->get_input(state->id);
    const std::string raw = input ? input : "";
    if (convert && api_->commit_composition(state->id)) {
        state->pendingRawCommit = takeCommit(api_, state->id);
    }
    if (state->pendingRawCommit.empty()) state->pendingRawCommit = raw;
    api_->clear_composition(state->id);
    cancelDelayedCorrection(*state);
}

void RimeRuntime::cancel(std::uint64_t session) {
    auto* state = findSession(session);
    if (!ready_ || !state || !api_->find_session(state->id)) return;
    state->pendingRawCommit.clear();
    api_->clear_composition(state->id);
    cancelDelayedCorrection(*state);
    (void)takeCommit(api_, state->id);
}

bool RimeRuntime::probeUpToDate() const {
    const auto contents = readSmallFile(stagingDirectory_ / L".engine-probe");
    if (!contents) return false;
    return *contents == std::string(XMJD_VERSION_STRING) + ":" + selectedSchema_;
}

// 引擎自检：装完/部署后自动把 k-a-d 的候选与上屏写进 Logs\engine-probe.log，
// 用于判断「顶功没生效」是引擎没提交还是前端丢了结果。只建临时会话，不影响输入。
void RimeRuntime::writeEngineProbe() {
    if (!initialized_ || !api_ || selectedSchema_.empty()) return;
    const RimeSessionId session = api_->create_session();
    if (!session) return;
    if (!api_->select_schema(session, selectedSchema_.c_str())) {
        api_->destroy_session(session);
        return;
    }
    auto takeCommit = [&]() {
        std::string text;
        RimeCommit commit{};
        RIME_STRUCT_INIT(RimeCommit, commit);
        const std::unique_ptr<RimeCommit, decltype(api_->free_commit)> cleanup(&commit, api_->free_commit);
        if (api_->get_commit(session, &commit) && commit.text) text = commit.text;
        return text;
    };
    auto describe = [&](const char* label, int handled, const std::string& commit) {
        std::string line = "key " + std::string(label) + " handled=" + (handled ? "1" : "0");
        line += " commit=\"" + commit + "\"";
        RimeContext context{};
        RIME_STRUCT_INIT(RimeContext, context);
        const std::unique_ptr<RimeContext, decltype(api_->free_context)> cleanup(&context, api_->free_context);
        if (api_->get_context(session, &context)) {
            if (context.composition.preedit) line += std::string(" preedit=\"") + context.composition.preedit + "\"";
            if (const char* input = api_->get_input(session)) line += std::string(" input=\"") + input + "\"";
            const int count = std::max(0, context.menu.num_candidates);
            line += " candidates=" + std::to_string(count);
            for (int i = 0; i < count && i < 6; ++i) {
                if (!context.menu.candidates[i].text) continue;
                line += " [" + std::to_string(i) + "]" + context.menu.candidates[i].text;
            }
        }
        return line;
    };

    std::string report = "schema=" + selectedSchema_ + "\n";
    for (const char* key = "kad"; *key; ++key) {
        const char label[2] = {*key, '\0'};
        const int handled = api_->process_key(session, *key, 0);
        report += describe(label, handled, takeCommit()) + "\n";
    }
    api_->destroy_session(session);
    writeFile(rootDirectory_ / L"Logs" / L"engine-probe.log", report);
    writeFile(stagingDirectory_ / L".engine-probe",
              std::string(XMJD_VERSION_STRING) + ":" + selectedSchema_);
}

void RimeRuntime::prepareCorrection() noexcept {
    try {
        const auto resources = executableDirectory_ / L"Resources" / L"MSIME";
        if (!RIME_API_AVAILABLE(api_, set_property) || !RIME_API_AVAILABLE(api_, get_property) ||
            !hasFile(resources / L"model.ort") || !hasFile(resources / L"vocab.tsv") ||
            !hasFile(resources / L"onnxruntime.dll")) return;
        correctionSchemas_ = correction::installHooks(compiledDirectory_, sharedDirectory_, userDirectory_, resources, sentenceOnlySchemas_);
        if (!correctionSchemas_.empty() && !correctionWorker_)
            correctionWorker_ = std::make_unique<correction::Worker>(resources);
    } catch (...) {
        correctionSchemas_.clear();
        sentenceOnlySchemas_.clear();
        OutputDebugStringW(L"XMJD MSIME hooks unavailable; continued ordinary Rime input.\n");
    }
}

bool RimeRuntime::correctionAvailable(std::uint64_t session, bool includeSentenceOnly) {
    auto* state = findSession(session);
    if (!state || !correctionWorker_ || correctionSchemas_.empty()) return false;
    RimeStatus status{};
    RIME_STRUCT_INIT(RimeStatus, status);
    const std::unique_ptr<RimeStatus, decltype(api_->free_status)> cleanup(&status, api_->free_status);
    return api_->get_status(state->id, &status) && status.schema_id && correctionSchemas_.count(status.schema_id) != 0 &&
           (includeSentenceOnly || !sentenceOnlySchemas_.count(status.schema_id));
}

void RimeRuntime::setCorrectionContext(std::uint64_t session, std::optional<std::string_view> text) {
    auto* state = findSession(session);
    if (!state || (!text && !state->correctionEnabled)) return;
    const char* raw = api_->get_input(state->id);
    if ((raw && *raw) || api_->get_option(state->id, "ascii_mode") || !correctionAvailable(session, true)) return;
    try {
        const auto p = text ? loadCorrectionPreferences(rootDirectory_) : CorrectionPreferences{false};
        state->sentenceOnly = !correctionAvailable(session);
        // Other schemes can supply their own live prefix. Never pass the
        // surrounding document to their Lua or use it to score short codes.
        state->precedingText = p.enabled && text && !state->sentenceOnly
            ? correction::trailingContext(*text) : std::string{};
        cancelDelayedCorrection(*state);
        state->pendingPool.clear();
        state->correction = {};
        state->correctionEnabled = p.enabled;
        state->singleCharacter = p.enabled && p.singleCharacter;
        state->enhanced = p.enabled && p.enhanced;
        state->hasChineseContext = state->enhanced && correction::hasChineseContext(state->precedingText);
        // A sentence can supply its own context even in an empty editor.
        api_->set_property(state->id, "xmjd6_msime_sentence_enabled", p.enabled ? "1" : "0");
        api_->set_property(state->id, "xmjd6_msime_sentence", "");
        api_->set_property(state->id, "xmjd6_msime_enhanced", state->enhanced ? "1" : "0");
        api_->set_property(state->id, "xmjd6_msime_epoch", std::to_string(++state->correctionEpoch).c_str());
        api_->set_property(state->id, "xmjd6_msime_scores", "");
        api_->set_property(state->id, "xmjd6_msime_strength", std::to_string(p.strength).c_str());
        api_->set_property(state->id, "xmjd6_msime_lead", std::to_string(p.leadTenths).c_str());
        const auto reset = p.learningReset ? std::to_string(p.learningReset) : std::string{};
        api_->set_property(state->id, "xmjd6_learning_reset", reset.c_str());
        api_->set_property(state->id, "xmjd6_context_features_enabled", state->precedingText.empty() ? "0" : "1");
        const auto prefix = "\x01" + state->precedingText;
        api_->set_property(state->id, "xmjd6_before_cursor", prefix.c_str());
    } catch (...) {
        cancelDelayedCorrection(*state);
        state->correctionEnabled = false;
        api_->set_property(state->id, "xmjd6_msime_sentence_enabled", "0");
        state->precedingText.clear();
        state->pendingPool.clear();
        state->correction = {};
        api_->set_property(state->id, "xmjd6_context_features_enabled", "0");
    }
}

namespace {
constexpr ULONGLONG kShortCorrectionPauseMs = 250;
constexpr ULONGLONG kEnhancedShortCodePauseMs = 150;
constexpr ULONGLONG kEnhancedLongCodePauseMs = 35;
}

std::optional<RimeRuntime::CorrectionTarget> RimeRuntime::correctionTarget(
    const Session& state, const Snapshot& snapshot) const {
    const auto& raw = snapshot.rawInput;
    if (!correctionWorker_ || !snapshot.correctionAvailable || !state.correctionEnabled || snapshot.asciiMode ||
        snapshot.page != 0 || snapshot.highlightedIndex != 0 || snapshot.candidates.empty() ||
        raw.size() < 2 || raw.size() > 4096) return std::nullopt;

    CorrectionTarget target;
    const auto base = "msime2\t" + std::to_string(state.correctionEpoch);
    char text[8192]{};
    if (api_->get_property(state.id, "xmjd6_msime_sentence", text, sizeof(text)) && text[0]) {
        // Only the ranker sees Rime's true word boundaries. Validate its
        // four-line snapshot against the current composition and first row.
        if (!RIME_API_AVAILABLE(api_, get_caret_pos) || api_->get_caret_pos(state.id) != raw.size())
            return std::nullopt;
        std::string_view fields(text);
        const auto take = [&]() -> std::string_view {
            const auto pos = fields.find('\n');
            if (pos == fields.npos) return {};
            const auto item = fields.substr(0, pos);
            fields.remove_prefix(pos + 1);
            return item;
        };
        const auto header = take();
        const auto spelling = take();
        const auto word = take();
        const auto& first = snapshot.candidates.front().text;
        constexpr std::size_t tokenLength = 16;
        const auto separator = base.size() + 1 + tokenLength;
        if (spelling != raw || word.empty() || word.size() > 64 || word.size() > first.size() ||
            first.compare(first.size() - word.size(), word.size(), word) != 0 ||
            header.size() <= separator || header.substr(0, base.size() + 1) != base + "." ||
            header[separator] != '\t' ||
            header.substr(base.size() + 1, tokenLength).find_first_not_of("0123456789abcdef") != header.npos ||
            fields.size() > kMaxCorrectionContextBytes || correction::trailingContext(fields) != fields)
            return std::nullopt;
        const auto code = header.substr(separator + 1);
        if (!correction::validCode(code) || code.size() >= raw.size() ||
            raw.compare(raw.size() - code.size(), code.size(), code) != 0)
            return std::nullopt;
        target.header = header;
        target.code = code;
        target.context = correction::trailingContext(state.precedingText + std::string(fields));
        target.sentence = true;
    } else {
        if (state.sentenceOnly || !correction::validCode(raw)) return std::nullopt;
        target.header = base + "\t" + raw;
        target.code = raw;
        target.context = state.precedingText;
    }
    if (target.context.empty()) return std::nullopt;
    const bool chinese = target.sentence ? correction::hasChineseContext(target.context) : state.hasChineseContext;
    target.enhanced = state.enhanced && chinese && (state.sentenceOnly || correction::enhancedCode(target.code));
    const bool single = target.code.size() == 2 && state.singleCharacter &&
        (!target.sentence || (chinese && correction::enhancedCode(target.code)));
    if (!target.enhanced && !single && target.code.size() < 4) return std::nullopt;
    return target;
}

void RimeRuntime::cancelDelayedCorrection(Session& state) noexcept {
    if (state.delayedHeader.empty()) return;
    state.delayedHeader.clear();
    state.delayedReadyAt = 0;
    state.pendingPool.clear();
    state.correction = {};
    api_->set_property(state.id, "xmjd6_msime_short_request", "");
    api_->set_property(state.id, "xmjd6_msime_request_missing", "");
}

bool RimeRuntime::submitCorrectionPool(Session& state, const CorrectionTarget& target) {
    char text[16'384]{};
    if (!api_->get_property(state.id, "xmjd6_msime_pool", text, sizeof(text))) return false;
    const std::string_view pool(text);
    const auto header = target.header + "\n";
    if (pool.substr(0, header.size()) != header) return false;
    if (state.pendingPool != pool) {
        state.pendingPool.assign(pool);
        state.correction = correctionWorker_->submit(target.context, state.pendingPool);
    }
    return state.correction.valid();
}

void RimeRuntime::queueCorrection(Session& state, Snapshot& snapshot) noexcept {
    try {
        const auto target = correctionTarget(state, snapshot);
        if (!target) {
            cancelDelayedCorrection(state);
            state.correction = {};
            state.pendingPool.clear();
            return;
        }
        const auto length = target->code.size();
        // A sentence needs a second pass even with ordinary correction only:
        // its first row did not exist when the translator was first queried.
        if (length == 2 || target->enhanced || target->sentence) {
            if (state.delayedHeader != target->header) {
                cancelDelayedCorrection(state);
                state.pendingPool.clear();
                state.correction = {};
                state.delayedHeader = target->header;
                const auto delay = length <= 3
                    ? (target->enhanced ? kEnhancedShortCodePauseMs : kShortCorrectionPauseMs)
                    : kEnhancedLongCodePauseMs;
                state.delayedReadyAt = GetTickCount64() + delay;
            }
            if (state.delayedReadyAt) {
                // Hidden expansion belongs to the timer; ordinary key processing stays responsive.
                snapshot.correctionPending = true;
                return;
            }
        } else {
            cancelDelayedCorrection(state);
        }
        snapshot.correctionPending = submitCorrectionPool(state, *target);
    } catch (...) {
        cancelDelayedCorrection(state);
        state.correction = {};
        state.pendingPool.clear();
    }
}

std::optional<Snapshot> RimeRuntime::refreshCandidates(std::uint64_t session) {
    auto* state = findSession(session);
    if (!state || !ready_ || !api_->find_session(state->id)) return std::nullopt;
    try {
        if (state->delayedReadyAt) {
            if (GetTickCount64() < state->delayedReadyAt) {
                Snapshot waiting;
                waiting.correctionPending = true;
                return waiting;
            }
            const auto target = correctionTarget(*state, snapshot(session, false));
            if (!target || target->header != state->delayedHeader) {
                cancelDelayedCorrection(*state);
                return std::nullopt;
            }
            state->delayedReadyAt = 0;
            api_->set_property(state->id, "xmjd6_msime_pool", "");
            // A retyped spelling may share the epoch. Invalidate its old response
            // before granting either hidden lookup lease.
            api_->set_property(state->id, "xmjd6_msime_scores", "");
            if (target->code.size() == 2 && state->singleCharacter) {
                const auto gate = target->header.substr(std::string_view("msime2\t").size());
                api_->set_property(state->id, "xmjd6_msime_short_request", gate.c_str());
            }
            if (target->enhanced || target->sentence) {
                api_->set_property(state->id, "xmjd6_msime_request_missing", target->header.c_str());
            }
            if (!submitCorrectionPool(*state, *target)) return std::nullopt;
        }
        if (!state->correction.valid()) return std::nullopt;
        if (state->correction.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            Snapshot pending;
            pending.correctionPending = true;
            return pending;
        }
        const auto scores = state->correction.get();
        if (scores.empty()) return std::nullopt;
        const auto target = correctionTarget(*state, snapshot(session, false));
        char text[16'384]{};
        if (!target || state->pendingPool.compare(0, target->header.size() + 1, target->header + "\n") != 0 ||
            !api_->get_property(state->id, "xmjd6_msime_pool", text, sizeof(text)) || state->pendingPool != text)
            return std::nullopt;
        api_->set_property(state->id, "xmjd6_msime_scores", scores.c_str());
        return snapshot(session, false);
    } catch (...) {
        return std::nullopt;
    }
}

Snapshot RimeRuntime::snapshot(std::uint64_t session, bool drainCommit) {
    Snapshot result;
    auto* state = findSession(session);
    if (!ready_ || !state || !api_->find_session(state->id)) return result;
    if (drainCommit) {
        result.commitText = std::move(state->pendingRawCommit);
        state->pendingRawCommit.clear();
        result.commitText += takeCommit(api_, state->id);
    }
    if (const char* input = api_->get_input(state->id)) result.rawInput.assign(input);
    if (drainCommit && !result.rawInput.empty() && !result.commitText.empty() &&
        state->correctionEpoch && !state->precedingText.empty()) {
        try {
            state->precedingText = correction::trailingContext(state->precedingText + result.commitText);
            state->hasChineseContext = state->enhanced && correction::hasChineseContext(state->precedingText);
            cancelDelayedCorrection(*state);
            state->pendingPool.clear();
            state->correction = {};
            api_->set_property(state->id, "xmjd6_msime_epoch", std::to_string(++state->correctionEpoch).c_str());
            api_->set_property(state->id, "xmjd6_msime_scores", "");
            const auto prefix = "\x01" + state->precedingText;
            api_->set_property(state->id, "xmjd6_before_cursor", prefix.c_str());
        } catch (...) { state->precedingText.clear(); }
    }

    RimeContext context{};
    RIME_STRUCT_INIT(RimeContext, context);
    const std::unique_ptr<RimeContext, decltype(api_->free_context)> contextCleanup(&context, api_->free_context);
    if (api_->get_context(state->id, &context)) {
        if (context.composition.preedit) result.preedit.assign(context.composition.preedit);
        const int cursor = std::max(0, context.composition.cursor_pos);
        result.caretUtf8Offset = std::min<std::size_t>(static_cast<std::size_t>(cursor), result.preedit.size());
        result.page = context.menu.page_no > 0 ? static_cast<std::uint32_t>(context.menu.page_no) : 0;
        result.pageSize = context.menu.page_size > 0 ? static_cast<std::uint32_t>(context.menu.page_size) : 0;
        result.highlightedIndex = context.menu.highlighted_candidate_index > 0
            ? static_cast<std::uint32_t>(context.menu.highlighted_candidate_index) : 0;
        result.lastPage = context.menu.is_last_page != 0;
        const int candidateCount = std::clamp(context.menu.num_candidates, 0, static_cast<int>(kMaxCandidates));
        for (int i = 0; i < candidateCount; ++i) {
            const auto& candidate = context.menu.candidates[i];
            if (!candidate.text) continue;
            Candidate item;
            item.text.assign(candidate.text);
            if (candidate.comment) item.comment.assign(candidate.comment);
            item.label = selectionLabel(context, i);
            result.candidates.push_back(std::move(item));
        }
    }

    RimeStatus status{};
    RIME_STRUCT_INIT(RimeStatus, status);
    const std::unique_ptr<RimeStatus, decltype(api_->free_status)> statusCleanup(&status, api_->free_status);
    if (api_->get_status(state->id, &status)) {
        result.asciiMode = status.is_ascii_mode != 0;
        result.correctionAvailable = correctionWorker_ && status.schema_id && correctionSchemas_.count(status.schema_id) != 0;
    }
    if (drainCommit) queueCorrection(*state, result);
    return result;
}
} // namespace xmjd::win
