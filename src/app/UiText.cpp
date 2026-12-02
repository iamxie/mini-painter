#include "app/UiText.h"

#include <windows.h>

#include <algorithm>
#include <cwchar>

#include "core/Lang.h"
#include "core/PathUtil.h"
#include "core/TextUtil.h"

namespace mp {

std::wstring fmt1(const wchar_t* key, const std::wstring& a) {
    const wchar_t* f = tr(key);
    std::wstring out(wcslen(f) + a.size() + 8, L'\0');
    int n = swprintf(out.data(), out.size(), f, a.c_str());
    out.resize(n > 0 ? static_cast<size_t>(n) : 0);
    return out;
}

std::wstring fmt2(const wchar_t* key, const std::wstring& a, const std::wstring& b) {
    const wchar_t* f = tr(key);
    std::wstring out(wcslen(f) + a.size() + b.size() + 8, L'\0');
    int n = swprintf(out.data(), out.size(), f, a.c_str(), b.c_str());
    out.resize(n > 0 ? static_cast<size_t>(n) : 0);
    return out;
}

std::wstring archiveErrorText(const ArchiveError& e) {
    if (e.reason == ArchiveFailure::System && e.systemError) return systemErrorText(e.systemError);
    if (e.reason == ArchiveFailure::Other && !e.detail.empty()) return e.detail;
    // plugin 缺了它要的檔：先一句有翻譯的，英文的細節（哪個 plugin、哪個檔）放括號裡。
    if (e.reason == ArchiveFailure::PluginMissingFile && !e.detail.empty())
        return fmt2(L"%s (%s)", tr(archiveFailureMessage(e.reason)), e.detail);
    return tr(archiveFailureMessage(e.reason));
}

std::wstring archiveIncompleteText(int written, int expected, bool solid, bool diskFull) {
    wchar_t msg[512];
    swprintf(msg, 512, tr(L"Unpacking was incomplete: only %d of %d images were written. The missing ones are skipped."), written, expected);
    std::wstring text = msg;
    if (diskFull)
        text += L"\n\n" + trs(L"The drive of the temp folder ran out of space while unpacking. Free up some space and open the archive again.");
    else if (solid)
        text += L"\n\n" + trs(L"This archive packs its files together (a solid archive), so one damaged spot can also ruin the files after it.");
    return text;
}

std::wstring archiveNoSpaceText(const std::wstring& tempRoot, unsigned long long freeBytes, unsigned long long reserveBytes,
                                unsigned long long needBytes) {
    std::wstring text = tr(L"Not enough free disk space to unpack this archive.");
    if (needBytes > 0) text += L"\n" + fmt1(L"Its images take %s.", fileSizeText(needBytes));
    text += L"\n" + fmt2(L"The drive of the temp folder has %s free, and %s of that is kept free (Edit > Settings > Archives).",
                        fileSizeText(freeBytes), fileSizeText(reserveBytes));
    text += L"\n" + fmt1(L"Free up some space on that drive first. Temp folder: %s", tempRoot);
    return text;
}

std::wstring lowDiskSpaceText(unsigned long long freeBytes, unsigned long long reserveBytes) {
    return fmt2(L"Disk space is running low: the drive of the temp folder has %s free, less than the %s that should stay free.",
                fileSizeText(freeBytes), fileSizeText(reserveBytes));
}

std::wstring unzipStateText(const std::wstring& root, unsigned long long unpackedBytes, bool hasFree, unsigned long long freeBytes) {
    const std::wstring size = fileSizeText(unpackedBytes);
    return fmt2(L"In use: %s (%s)", root,
                hasFree ? fmt2(L"unpacked files: %s, free on the drive: %s", size, fileSizeText(freeBytes))
                        : fmt1(L"unpacked files: %s", size));
}

namespace {
// 已經翻譯好的格式字串填一個 %s。（fmt1 要的是 key 的字串常值；這裡的 key 來自 core 的 trKey。）
std::wstring fillOne(const wchar_t* format, const std::wstring& a) {
    std::wstring out(wcslen(format) + a.size() + 8, L'\0');
    int n = swprintf(out.data(), out.size(), format, a.c_str());
    out.resize(n > 0 ? static_cast<size_t>(n) : 0);
    return out;
}
} // namespace

std::wstring updateErrorText(const UpdateError& e) {
    if (e.ok() || e.cancelled()) return L"";
    const wchar_t* format = tr(updateErrorMessage(e.code));
    std::wstring text;
    switch (e.code) {
    case UpdateErrorCode::HttpStatus: {
        wchar_t buf[128];
        swprintf(buf, 128, format, e.httpStatus);
        text = buf;
        break;
    }
    case UpdateErrorCode::UnpackFailed: text = fillOne(format, archiveErrorText(e.archive)); break;
    case UpdateErrorCode::BadUrl:
    case UpdateErrorCode::FolderInTheWay:
    case UpdateErrorCode::RenameFailed:
    case UpdateErrorCode::CopyFailed:
    case UpdateErrorCode::FolderNotWritable: text = fillOne(format, e.detail); break;
    default: text = format; break;
    }
    if (e.systemError != 0) text = fmt2(L"%s (%s)", text, systemErrorText(e.systemError));
    return text;
}

std::wstring updateFailureText(const UpdateError& e) {
    switch (e.code) {
    case UpdateErrorCode::BadUrl:
    case UpdateErrorCode::NetworkUnavailable:
    case UpdateErrorCode::ConnectFailed:
    case UpdateErrorCode::HttpStatus:
    case UpdateErrorCode::DownloadInterrupted:
    case UpdateErrorCode::ResponseTooLarge:
    case UpdateErrorCode::CreateFileFailed:
    case UpdateErrorCode::WriteFileFailed: return fmt1(L"The download failed: %s", updateErrorText(e));
    default: return updateErrorText(e);
    }
}

namespace {
// 系統對這個碼的說明，去掉結尾的換行與句點；查不到回空字串。
std::wstring systemMessage(unsigned long code) {
    wchar_t buf[512];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, buf, 512, nullptr);
    std::wstring s(buf, n);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ' || s.back() == L'.' || s.back() == L'。'))
        s.pop_back();
    return s;
}
} // namespace

std::wstring systemErrorText(unsigned long code) {
    std::wstring s = systemMessage(code);
    return s.empty() ? L"error " + std::to_wstring(code) : s;
}

std::wstring flattenErrorText(const wchar_t* kind, long hr) {
    std::wstring text = tr(L"Could not draw the annotations onto the image");
    if (kind && *kind) text += std::wstring(L" [") + kind + L"]";
    if (hr != 0) {
        const wchar_t* f = tr(L"%s (HRESULT 0x%08X)");
        std::wstring out(wcslen(f) + text.size() + 16, L'\0');
        int n = swprintf(out.data(), out.size(), f, text.c_str(), static_cast<unsigned>(hr));
        out.resize(n > 0 ? static_cast<size_t>(n) : 0);
        text = out;
        // 系統查得到說明才加（記憶體不足這類通用的碼、Direct2D 的碼在 Win10 都查得到），查不到就只留代碼。
        if (std::wstring why = systemMessage(static_cast<unsigned long>(hr)); !why.empty()) text = fmt2(L"%s (%s)", text, why);
    }
    return text;
}

std::wstring ioErrorText(const IoError& e) {
    if (e.ok()) return L"";
    const wchar_t* key = ioErrorMessage(e.code);
    const bool hasDetail = e.code == IoErrorCode::UnsupportedSaveFormat || e.code == IoErrorCode::PluginFailed;
    std::wstring text = hasDetail ? fmt1(key, e.detail) : trs(key);
    if (e.hresult != 0) {
        const wchar_t* f = tr(L"%s (HRESULT 0x%08X)");
        std::wstring out(wcslen(f) + text.size() + 16, L'\0');
        int n = swprintf(out.data(), out.size(), f, text.c_str(), static_cast<unsigned>(e.hresult));
        out.resize(n > 0 ? static_cast<size_t>(n) : 0);
        text = out;
    }
    if (e.systemError != 0) text = fmt2(L"%s (%s)", text, systemErrorText(e.systemError));
    return text;
}

std::wstring metaLabelText(const MetaItem& item) { return item.labelIsKey ? trs(item.label.c_str()) : item.label; }

std::wstring metaValueText(const MetaValue& value) {
    wchar_t buf[64];
    switch (value.kind) {
    case MetaValue::Kind::Text: return value.text;
    case MetaValue::Kind::ByteCount:
        swprintf(buf, 64, tr(L"(%lu bytes)"), static_cast<unsigned long>(value.number));
        return buf;
    case MetaValue::Kind::Bool: return value.number ? tr(L"Yes") : tr(L"No");
    case MetaValue::Kind::UnknownType:
        swprintf(buf, 64, tr(L"(type %u)"), static_cast<unsigned>(value.number));
        return buf;
    }
    return L"";
}

std::wstring fileSizeText(unsigned long long bytes) { return formatFileSize(bytes, tr(L"%llu bytes")); }

std::wstring previewInfoText(int width, int height, int bits, unsigned long long bytes, long long mtime) {
    const wchar_t* sep = L"  ·  ";
    std::wstring s = std::to_wstring(width) + L" × " + std::to_wstring(height);
    if (bits > 0) s += sep + fmt1(L"%s bit", std::to_wstring(bits));
    s += sep + fileSizeText(bytes);
    if (mtime != 0) {
        FILETIME utc{static_cast<DWORD>(mtime & 0xFFFFFFFF), static_cast<DWORD>(static_cast<unsigned long long>(mtime) >> 32)}, local{};
        SYSTEMTIME st{};
        wchar_t date[64] = L"", time[64] = L"";
        if (FileTimeToLocalFileTime(&utc, &local) && FileTimeToSystemTime(&local, &st) &&
            GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &st, nullptr, date, 64, nullptr) &&
            GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, time, 64))
            s += L"\n" + std::wstring(date) + L" " + time;
    }
    return s;
}

std::wstring pluginDisplayName(const std::vector<PluginEntry>& entries, const std::wstring& id) {
    auto same = [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; };
    auto it = std::find_if(entries.begin(), entries.end(), [&](const PluginEntry& e) { return same(e.id, id); });
    if (it == entries.end() || !it->manifest.ok()) return id;
    const std::wstring& name = it->manifest.manifest.name;
    // 同一個 plugin 裝了兩份（或兩個 plugin 取了同一個名字）：加上 id 才分得出來。
    const bool duplicate = std::any_of(entries.begin(), entries.end(), [&](const PluginEntry& e) {
        return &e != &*it && e.manifest.ok() && same(e.manifest.manifest.name, name);
    });
    return duplicate ? fmt2(L"%s (%s)", name, it->id) : name;
}

std::wstring quotedNameList(const std::vector<std::wstring>& names) {
    if (names.empty()) return L"";
    std::wstring out = fmt1(L"“%s”", names[0]);
    for (size_t i = 1; i < names.size(); ++i)
        out = i + 1 == names.size() ? fmt2(L"%s and “%s”", out, names[i]) : fmt2(L"%s, “%s”", out, names[i]);
    return out;
}

std::wstring pluginCrashText(const std::wstring& name, const PluginCrash& c) {
    const std::wstring quoted = quotedNameList({name});
    const std::wstring text =
        c.path.empty()
            ? fmt1(L"Last time mpainter crashed because the plugin %s failed, so the plugin has been disabled. "
                   L"To use it again, enable it on the “Plugins” page in Settings.",
                   quoted)
            : fmt2(L"Last time mpainter crashed while reading %s because the plugin %s failed, so the plugin has been disabled. "
                   L"To use it again, enable it on the “Plugins” page in Settings.",
                   fileNameOf(c.path), quoted);
    std::wstring diag = c.pluginId;
    if (!c.func.empty()) diag += L", " + c.func;
    wchar_t code[32];
    swprintf(code, 32, L"0x%08lX", c.exceptionCode);
    diag += L", ";
    diag += c.exceptionCode ? code : L"no exception record";
    return fmt2(L"%s (%s)", text, diag);
}

std::wstring pluginConflictText(const std::vector<std::wstring>& names, const PluginConflictGroup& g) {
    std::wstring exts, diagExts;
    for (const auto& e : g.extensions) {
        exts += (exts.empty() ? L"" : L"/") + e;
        diagExts += (diagExts.empty() ? L"" : L", ") + e;
    }
    const std::wstring text =
        names.size() == 2
            ? fmt2(L"The plugins %s both want to open %s files and cannot be enabled together, so both have been disabled. "
                   L"Go to the “Plugins” page in Settings and choose one to enable.",
                   quotedNameList(names), exts)
            : fmt2(L"The plugins %s all want to open %s files and cannot be enabled together, so all of them have been disabled. "
                   L"Go to the “Plugins” page in Settings and choose one to enable.",
                   quotedNameList(names), exts);
    std::wstring diag = L"plugin conflict: ";
    for (size_t i = 0; i < g.ids.size(); ++i) diag += (i ? L", " : L"") + g.ids[i];
    diag += L": " + diagExts;
    return fmt2(L"%s (%s)", text, diag);
}

std::wstring pluginProblemText(const PluginEntry& e, const PluginLoadResult* loaded) {
    const ManifestRead& m = e.manifest;
    switch (m.error) {
    case ManifestError::Unreadable:
        return fmt2(L"%s (%s)", trs(L"The plugin file could not be read."), L"manifest unreadable, error " + std::to_wstring(m.systemError));
    case ManifestError::NotFound: return fmt2(L"%s (%s)", trs(L"This is not an mpainter plugin."), L"no MPAINTER_PLUGIN resource");
    case ManifestError::Invalid: return fmt2(L"%s (%s)", trs(L"The plugin information is not valid."), L"bad manifest: " + m.problem);
    case ManifestError::None: break;
    }
    const wchar_t* otherVersion = trKey(L"This plugin was made for a different version of mpainter.");
    if (!pluginApiSupported(m.manifest.api))
        return fmt2(L"%s (%s)", trs(otherVersion),
                    L"plugin api " + std::to_wstring(m.manifest.api) + L", mpainter api " + std::to_wstring(kPluginApiOldest) +
                        L"-" + std::to_wstring(kPluginApiVersion));
    if (!loaded) return L"";
    switch (loaded->error) {
    case PluginLoadError::LoadFailed:
        return fmt2(L"%s (%s)", fmt1(L"The plugin could not be loaded: %s", systemErrorText(loaded->systemError)),
                    L"LoadLibrary error " + std::to_wstring(loaded->systemError));
    case PluginLoadError::NoEntry: return fmt2(L"%s (%s)", trs(L"This is not an mpainter plugin."), L"missing export: mpPluginGetFuncs for image formats, mpArchiveGetFuncs for archive formats");
    case PluginLoadError::Incompatible: return fmt2(L"%s (%s)", trs(otherVersion), L"the entry function returned no usable table");
    default: return L"";
    }
}

std::wstring pluginStatusText(const PluginEntry& e, bool checked, const PluginSetting* record, const PluginLoadResult* loaded) {
    if (pluginStaticCheck(e) != PluginLoadError::None) return tr(L"Cannot be used");
    const bool running = loaded && loaded->error == PluginLoadError::None;
    if (checked) {
        if (running) return tr(L"Enabled");
        return loaded ? tr(L"Could not load") : tr(L"Enabled after restart");
    }
    if (running) return tr(L"Disabled after restart");
    if (record && record->state == PluginState::Crashed) return tr(L"Disabled: it crashed mpainter");
    if (record && record->state == PluginState::Conflict) return tr(L"Disabled: conflicts with another plugin");
    return tr(L"Disabled");
}

std::wstring editLockText(EditLock lock) {
    switch (lock) {
    case EditLock::Archive:
        return tr(L"This image is inside an archive and is read-only.\n\nExtract the archive first if you want to edit it.");
    case EditLock::Plugin:
        return tr(L"This image was opened by a plugin and is read-only.\n\nUse Export As to save a copy in another format.");
    case EditLock::Format:
        return tr(L"mpainter cannot save this image format, so the image is read-only.\n\nUse Export As to save a copy in another format.");
    case EditLock::None: break;
    }
    return L"";
}

} // namespace mp
