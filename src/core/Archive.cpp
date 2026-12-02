#include "core/Archive.h"

#include <windows.h>
#include <shlwapi.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <bit7z/bit7zlibrary.hpp>
#include <bit7z/bitarchivereader.hpp>
#include <bit7z/biterror.hpp>
#include <bit7z/bitexception.hpp>
#include <bit7z/bitformat.hpp>

#include "core/Lang.h"
#include "core/PathUtil.h"
#include "core/PluginRun.h"
#include "core/Plugins.h"
#include "core/TempDir.h"
#include "core/TextUtil.h"
#include "plugins/sdk/mpainter_plugin.h"

namespace mp {

namespace {

// 7z.dll（自動更新的 extractAll 用）。載入後不卸載；用到的人各拿一份 shared_ptr，不靠「反正不會釋放」這個前提。
// Bit7zLibrary 裡只有 DLL 的 handle 與 CreateObject 的函式指標，多條執行緒可以共用同一個（各開各的 reader）。
std::shared_ptr<bit7z::Bit7zLibrary> g_lib;
std::mutex g_libMutex;

std::shared_ptr<bit7z::Bit7zLibrary> library() {
    std::lock_guard<std::mutex> lock(g_libMutex);
    return g_lib;
}

// 沒有副檔名的項目只在這麼大以內才解出來看檔頭，免得把一個幾 GB 的不明檔也解了。
constexpr uint64_t kNoExtMaxBytes = 64ull << 20;
// plugin 放暫存檔的資料夾（例如 .tar.gz 裡面那個 tar），在目標資料夾底下；解完就刪。
constexpr wchar_t kScratchName[] = L"_scratch";

// bit7z 的例外 → 原因代碼（extractAll）。認得的種類給代碼（畫面上有翻譯）；Windows 的錯誤給錯誤碼；其他的留它的英文訊息。
ArchiveError errorOf(const bit7z::BitException& e) {
    ArchiveError err;
    const auto& c = e.code();
    if (c == bit7z::BitFailureSource::CRCError) err.reason = ArchiveFailure::CrcError;
    else if (c == bit7z::BitFailureSource::DataError) err.reason = ArchiveFailure::DataError;
    else if (c == bit7z::BitFailureSource::HeadersError) err.reason = ArchiveFailure::HeadersError;
    else if (c == bit7z::BitFailureSource::UnexpectedEnd) err.reason = ArchiveFailure::UnexpectedEnd;
    else if (c == bit7z::BitFailureSource::OperationNotSupported) err.reason = ArchiveFailure::UnsupportedMethod;
    else if (c == bit7z::BitFailureSource::InvalidArchive || c == bit7z::BitFailureSource::FormatDetectionError)
        err.reason = ArchiveFailure::InvalidArchive;
    else {
        const HRESULT hr = e.hresultCode();
        if (HRESULT_FACILITY(hr) == FACILITY_WIN32 && HRESULT_CODE(hr) != 0) {
            err.reason = ArchiveFailure::System;
            err.systemError = static_cast<unsigned long>(HRESULT_CODE(hr));
        } else {
            err.reason = ArchiveFailure::Other;
            err.detail = utf8ToWide(e.what());
        }
    }
    return err;
}

ArchiveError errorOf(ArchiveFailure reason) {
    ArchiveError err;
    err.reason = reason;
    return err;
}

bool onDisk(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool anyArchivePlugin() { return !pluginArchiveExtensions().empty(); }

// plugin 回報的代碼 → 原因。認得的種類給代碼（畫面上有翻譯）；Windows 的錯誤給錯誤碼；
// 其他的留英文：哪個 plugin、哪個函式、回了什麼、它自己的說明（不翻譯，給回報問題用）。
ArchiveError pluginError(const std::wstring& id, const char* func, int32_t rc, uint32_t systemError, const char* message) {
    ArchiveError err;
    switch (rc) {
    case MP_ARC_NOT_ARCHIVE: err.reason = ArchiveFailure::InvalidArchive; return err;
    case MP_ARC_DATA_ERROR:
    case MP_ARC_WRONG_PASSWORD: err.reason = ArchiveFailure::DataError; return err;
    case MP_ARC_CRC_ERROR: err.reason = ArchiveFailure::CrcError; return err;
    case MP_ARC_HEADERS_ERROR: err.reason = ArchiveFailure::HeadersError; return err;
    case MP_ARC_TRUNCATED: err.reason = ArchiveFailure::UnexpectedEnd; return err;
    case MP_ARC_UNSUPPORTED: err.reason = ArchiveFailure::UnsupportedMethod; return err;
    case MP_ARC_SYSTEM:
        if (systemError != 0) {
            err.reason = ArchiveFailure::System;
            err.systemError = systemError;
            return err;
        }
        break;
    default: break;
    }
    // plugin 自己要的檔（例如 sevenzip 要的 7z.dll）不見了：畫面上先說一句有翻譯的，英文的細節跟在後面。
    err.reason = rc == MP_ARC_MISSING_FILE ? ArchiveFailure::PluginMissingFile : ArchiveFailure::Other;
    wchar_t head[128];
    swprintf(head, 128, L"%ls, %hs returned %d", id.c_str(), func, rc);
    err.detail = head;
    if (message && *message) err.detail += L": " + utf8ToWide(message);
    return err;
}

// 加密項目上的這幾種失敗，最可能的原因是密碼錯（錯的密碼解出來的是亂碼，檢查碼對不上）。
bool isPasswordCode(int32_t rc) { return rc == MP_ARC_WRONG_PASSWORD || rc == MP_ARC_DATA_ERROR || rc == MP_ARC_CRC_ERROR; }

// 主程式給 plugin 的三個回呼。例外不能穿過 C 介面：回呼裡丟的（記憶體不足）記在 failed，同時要 plugin 停手。
struct HostSink {
    std::function<bool(uint64_t done, uint64_t total)> progress;                    // 回 false 取消
    std::function<void(uint32_t index, const MpArchiveEntry& entry)> entry;         // list
    std::function<void(uint32_t index, int32_t result, uint32_t systemError)> done; // extract
    bool cancelled = false;
    bool failed = false;
};

int32_t hostProgress(void* context, uint64_t done, uint64_t total) {
    auto* s = static_cast<HostSink*>(context);
    if (s->cancelled) return 0;
    try {
        if (s->progress && !s->progress(done, total)) s->cancelled = true;
    } catch (...) {
        s->failed = s->cancelled = true;
    }
    return s->cancelled ? 0 : 1;
}

void hostEntry(void* context, uint32_t index, const MpArchiveEntry* entry) {
    auto* s = static_cast<HostSink*>(context);
    if (!entry || !entry->path || !s->entry) return;
    try {
        s->entry(index, *entry);
    } catch (...) {
        s->failed = s->cancelled = true;
    }
}

void hostDone(void* context, uint32_t index, int32_t result, uint32_t systemError) {
    auto* s = static_cast<HostSink*>(context);
    if (!s->done) return;
    try {
        s->done(index, result, systemError);
    } catch (...) {
        s->failed = s->cancelled = true;
    }
}

// 向 plugin 開著的一個壓縮檔。每次呼叫 plugin 都記在當掉紀錄裡（PluginCallScope）。
class PluginArchive {
public:
    PluginArchive(ArchivePluginMatch match, const std::wstring& path) : match_(std::move(match)), path_(path) {}
    ~PluginArchive() { close(); }
    PluginArchive(const PluginArchive&) = delete;
    PluginArchive& operator=(const PluginArchive&) = delete;

    const std::wstring& id() const { return match_.plugin->id; }
    bool solid() const { return solid_; }

    // scratchDir 空的 = 不給暫存資料夾（只是看一下）。
    int32_t open(const std::wstring& password, const std::wstring& scratchDir, uint64_t scratchLimit, HostSink& sink, MpArchiveError& err) {
        MpArchiveOpen args{};
        args.path = path_.c_str();
        args.password = password.empty() ? nullptr : password.c_str();
        args.scratchDir = scratchDir.empty() ? nullptr : scratchDir.c_str();
        args.scratchLimit = scratchLimit;
        const MpArchiveHost host = hostOf(sink);
        MpArchiveInfo info{};
        MpArchive* handle = nullptr;
        const int32_t rc = call("archive open", err, [&](MpArchiveError* e) { return funcs()->open(&args, &host, &handle, &info, e); });
        if (rc != MP_ARC_OK) return rc; // 失敗時 plugin 不該留下 handle；留了也不碰（不知道它是什麼狀態）
        if (!handle) {
            strcpy_s(err.message, "returned success without an archive");
            return MP_ARC_INTERNAL;
        }
        handle_ = handle;
        solid_ = (info.flags & MP_ARC_SOLID) != 0;
        return MP_ARC_OK;
    }

    int32_t list(HostSink& sink, MpArchiveError& err) {
        const MpArchiveHost host = hostOf(sink);
        return call("archive list", err, [&](MpArchiveError* e) { return funcs()->list(handle_, &host, e); });
    }

    int32_t extract(const std::wstring& destDir, const std::vector<MpArchiveWant>& wants, HostSink& sink, MpArchiveError& err) {
        const MpArchiveHost host = hostOf(sink);
        return call("archive extract", err,
                    [&](MpArchiveError* e) { return funcs()->extract(handle_, destDir.c_str(), wants.data(), wants.size(), &host, e); });
    }

    int32_t test(uint32_t index, HostSink& sink, MpArchiveError& err) {
        const MpArchiveHost host = hostOf(sink);
        return call("archive test", err, [&](MpArchiveError* e) { return funcs()->test(handle_, index, &host, e); });
    }

    void close() {
        if (!handle_) return;
        PluginCallScope scope(id(), "archive close", path_);
        funcs()->close(handle_);
        handle_ = nullptr;
    }

private:
    const MpArchiveFuncs* funcs() const { return match_.plugin->archiveFuncs; }
    static MpArchiveHost hostOf(HostSink& sink) { return MpArchiveHost{&sink, &hostProgress, &hostEntry, &hostDone}; }

    template <class Fn>
    int32_t call(const char* func, MpArchiveError& err, Fn&& fn) {
        std::memset(&err, 0, sizeof(err));
        int32_t rc = MP_ARC_INTERNAL;
        {
            PluginCallScope scope(id(), func, path_);
            rc = fn(&err);
        }
        err.message[sizeof(err.message) - 1] = '\0';
        return rc;
    }

    ArchivePluginMatch match_;
    const std::wstring path_;
    MpArchive* handle_ = nullptr;
    bool solid_ = false;
};

// extractImages 的本體，一個階段一個函式。每個階段回 true 才往下做；回 false 時 r_ 已經是要回傳的結果。
class ImageExtraction {
public:
    ImageExtraction(ArchivePluginMatch plugin, const std::wstring& archivePath, const std::wstring& destDir, const ExtractOptions& opt)
        : archive_(std::move(plugin), archivePath), destDir_(destDir), opt_(opt) {
        sink_.progress = opt_.progress;
    }

    ArchiveResult run() {
        if (prepareDest() && open() && pickItems() && checkRoom() && extract()) collect();
        archive_.close(); // plugin 先關掉它在暫存資料夾裡的檔，才刪得掉
        removeDirectoryRecursive(scratchDir());
        if (!r_.usable() && createdDest_) RemoveDirectoryW(destDir_.c_str()); // 自己建的、還是空的才刪得掉
        return std::move(r_);
    }

private:
    struct Item {
        uint32_t index;        // plugin 給這個項目的編號
        std::wstring name;     // 壓縮檔內的路徑，/ 分隔
        std::wstring diskName; // 磁碟上的檔名（序號）
        bool noExt;
        uint64_t size;
        bool encrypted;
        bool reported = false; // plugin 回報過結果了
        bool landed = false;   // 已經完整寫到磁碟
    };

    bool stop(ArchiveStatus status) {
        r_.status = status;
        return false;
    }
    bool stop(ArchiveStatus status, ArchiveError error) {
        r_.error = std::move(error);
        return stop(status);
    }
    // 回呼裡丟過例外（記憶體不足）：plugin 已經被要求停手，這一趟的結果不能用。
    bool sinkBroken() {
        if (!sink_.failed) return false;
        ArchiveError err;
        err.reason = ArchiveFailure::Other;
        err.detail = L"out of memory";
        stop(ArchiveStatus::Failed, std::move(err));
        return true;
    }
    std::wstring diskPath(const Item& it) const { return destDir_ + L"\\" + it.diskName; }
    std::wstring scratchDir() const { return destDir_ + L"\\" + kScratchName; }
    // 解完之後目標磁碟至少要剩的空間。
    uint64_t reserve() const { return std::max(opt_.reserveBytes, kArchiveMinReserveBytes); }

    // 1. 目標資料夾。先建好：plugin 的暫存資料夾在它底下（plugin 自己建那一層）。
    bool prepareDest() {
        createdDest_ = !isDirectoryPath(destDir_);
        if (!createDirectories(destDir_)) return stop(ArchiveStatus::Failed, errorOf(ArchiveFailure::CannotCreateFolder));
        // plugin 的暫存檔最多能寫多少：不超過圖片總量的上限，也不超過磁碟剩下的扣掉要保留的。
        scratchLimit_ = opt_.maxTotalBytes;
        ULARGE_INTEGER freeBytes{};
        if (GetDiskFreeSpaceExW(destDir_.c_str(), &freeBytes, nullptr, nullptr)) {
            const uint64_t room = freeBytes.QuadPart > reserve() ? freeBytes.QuadPart - reserve() : 0;
            if (room < scratchLimit_) {
                scratchLimit_ = room;
                scratchLimitIsSpace_ = true;
                freeAtStart_ = freeBytes.QuadPart;
            }
        }
        return true;
    }

    // 2. 開檔（加密檔頭的壓縮檔在這裡就要密碼；有外層的格式 plugin 在這裡先解外層）。
    bool open() {
        MpArchiveError err;
        const int32_t rc = archive_.open(opt_.password, scratchDir(), scratchLimit_, sink_, err);
        if (sinkBroken()) return false;
        switch (rc) {
        case MP_ARC_OK: break;
        case MP_ARC_NEED_PASSWORD:
        case MP_ARC_WRONG_PASSWORD: return stop(opt_.password.empty() ? ArchiveStatus::NeedPassword : ArchiveStatus::WrongPassword);
        case MP_ARC_CANCELLED: return stop(ArchiveStatus::Cancelled);
        case MP_ARC_TOO_LARGE:
            if (!scratchLimitIsSpace_) return stop(ArchiveStatus::TooLarge);
            r_.freeBytes = freeAtStart_;
            return stop(ArchiveStatus::NoSpace);
        default: return stop(ArchiveStatus::NotArchive, pluginError(archive_.id(), "archive open", rc, err.systemError, err.message));
        }
        if (sink_.cancelled) return stop(ArchiveStatus::Cancelled);
        r_.solid = archive_.solid();
        return true;
    }

    // 3. 挑項目：支援的副檔名，或完全沒有副檔名的小檔（解出來再看檔頭）。依壓縮檔內完整路徑自然排序，
    // 序號照這個順序給：磁碟上的順序就是閱讀順序。
    bool pickItems() {
        sink_.entry = [this](uint32_t index, const MpArchiveEntry& e) {
            std::wstring rel = e.path;
            for (auto& ch : rel)
                if (ch == L'\\') ch = L'/';
            if (isArchiveEntrySkipped(rel)) return;
            const std::wstring ext = extensionOf(rel);
            const bool noExt = ext.empty();
            if (noExt ? e.size > kNoExtMaxBytes : !isSupportedExtension(ext)) return;
            if (byIndex_.count(index)) return; // 同一個編號回報兩次：只認第一次
            const bool encrypted = (e.flags & MP_ARC_ENTRY_ENCRYPTED) != 0;
            byIndex_[index] = items_.size();
            items_.push_back({index, std::move(rel), L"", noExt, e.size, encrypted});
            r_.totalBytes += e.size;
            if (encrypted) anyEncrypted_ = true;
        };
        MpArchiveError err;
        const int32_t rc = archive_.list(sink_, err);
        sink_.entry = nullptr;
        if (sinkBroken()) return false;
        if (rc == MP_ARC_CANCELLED || sink_.cancelled) return stop(ArchiveStatus::Cancelled);
        if (rc != MP_ARC_OK) return stop(ArchiveStatus::Failed, pluginError(archive_.id(), "archive list", rc, err.systemError, err.message));
        if (items_.empty()) return stop(ArchiveStatus::NoImages);
        if (anyEncrypted_ && opt_.password.empty()) return stop(ArchiveStatus::NeedPassword);
        if (r_.totalBytes > opt_.maxTotalBytes) return stop(ArchiveStatus::TooLarge);
        std::stable_sort(items_.begin(), items_.end(),
                         [](const Item& a, const Item& b) { return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0; });
        byIndex_.clear();
        for (size_t i = 0; i < items_.size(); ++i) {
            wchar_t buf[16];
            swprintf(buf, 16, L"%05u", static_cast<unsigned>(i + 1));
            items_[i].diskName = std::wstring(buf) + (items_[i].noExt ? L"" : extensionOf(items_[i].name));
            byIndex_[items_[i].index] = i;
        }
        return true;
    }

    // 4. 剩餘空間（plugin 的暫存檔已經寫了，這裡看到的是扣掉它之後的）。
    bool checkRoom() {
        ULARGE_INTEGER freeBytes{};
        if (GetDiskFreeSpaceExW(destDir_.c_str(), &freeBytes, nullptr, nullptr) &&
            (freeBytes.QuadPart < r_.totalBytes || freeBytes.QuadPart - r_.totalBytes < reserve())) {
            r_.freeBytes = freeBytes.QuadPart;
            return stop(ArchiveStatus::NoSpace);
        }
        return true;
    }

    // 5. 解壓：請 plugin 把挑中的項目寫成序號檔名，逐項回報。plugin 遇到壞掉的項目會繼續做其他的。
    // 密碼錯的判定：第一個失敗落在加密項目上、是密碼類的錯誤、而且沒有任何加密項目解成功 → WrongPassword
    // （錯密碼一定在第一個加密項目就倒）；已經有加密項目解成功過，之後再出的資料錯誤就是損毀，不是密碼。
    bool extract() {
        std::vector<size_t> order(items_.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return items_[a].index < items_[b].index; });
        std::vector<MpArchiveWant> wants;
        wants.reserve(order.size());
        for (size_t i : order) wants.push_back({items_[i].index, items_[i].diskName.c_str()});

        bool firstOnEncrypted = false;
        uint32_t firstSystemError = 0;
        sink_.done = [&](uint32_t index, int32_t result, uint32_t systemError) {
            auto found = byIndex_.find(index);
            if (found == byIndex_.end()) return;
            Item& it = items_[found->second];
            if (it.reported) return;
            it.reported = true;
            if (result == MP_ARC_OK && onDisk(diskPath(it))) {
                it.landed = true;
                if (it.encrypted) encryptedOk_ = true;
                return;
            }
            if (firstFailure_ == MP_ARC_OK) {
                firstFailure_ = result == MP_ARC_OK ? MP_ARC_INTERNAL : result; // 說成功卻沒有檔
                firstOnEncrypted = it.encrypted;
                firstSystemError = systemError;
            }
        };
        MpArchiveError err;
        const int32_t rc = archive_.extract(destDir_, wants, sink_, err);
        sink_.done = nullptr;
        if (sinkBroken()) return false;
        if (rc == MP_ARC_CANCELLED || sink_.cancelled) return stop(ArchiveStatus::Cancelled);
        if (rc != MP_ARC_OK && firstFailure_ == MP_ARC_OK) { // 整個呼叫放棄了，沒有哪一項先回報失敗
            firstFailure_ = rc;
            firstOnEncrypted = anyEncrypted_;
            firstSystemError = err.systemError;
        }
        // 沒落地的（失敗的、plugin 沒回報的）可能寫到一半：刪掉。
        for (const Item& it : items_)
            if (!it.landed) DeleteFileW(diskPath(it).c_str());
        if (firstFailure_ != MP_ARC_OK) {
            if (firstOnEncrypted && isPasswordCode(firstFailure_) && !encryptedOk_) return stop(ArchiveStatus::WrongPassword);
            r_.error = pluginError(archive_.id(), "archive extract", firstFailure_, firstSystemError, err.message);
        }
        return true;
    }

    // 6. 清單：沒落地的從清單拿掉並回 Incomplete，呼叫端提示後照開剩下的。沒有副檔名的看檔頭，是圖片才留下並補副檔名。
    void collect() {
        r_.expected = static_cast<int>(items_.size());
        for (const Item& it : items_) {
            if (!it.landed) continue;
            std::wstring path = diskPath(it);
            if (it.noExt) {
                const std::wstring ext = sniffImageExtension(path);
                if (ext.empty()) { // 不是圖片，本來就不算
                    DeleteFileW(path.c_str());
                    --r_.expected;
                    continue;
                }
                if (MoveFileW(path.c_str(), (path + ext).c_str())) path += ext;
            }
            r_.files.push_back(path);
            r_.names.push_back(it.name);
        }
        r_.written = static_cast<int>(r_.files.size());
        if (r_.files.empty()) {
            // 一張都沒解出來：本來就沒有圖，或整個壞了。
            r_.status = r_.expected == 0 ? ArchiveStatus::NoImages
                        : firstFailure_ == MP_ARC_OK ? ArchiveStatus::Incomplete
                                                     : ArchiveStatus::Failed;
            return;
        }
        r_.status = r_.written < r_.expected ? ArchiveStatus::Incomplete : ArchiveStatus::Ok;
        if (r_.status == ArchiveStatus::Ok) r_.error = {};
    }

    PluginArchive archive_;
    const std::wstring destDir_;
    const ExtractOptions& opt_;
    HostSink sink_;
    ArchiveResult r_;
    std::vector<Item> items_;
    std::unordered_map<uint32_t, size_t> byIndex_; // plugin 的編號 → items_ 的位置
    bool createdDest_ = false;
    uint64_t scratchLimit_ = 0;
    bool scratchLimitIsSpace_ = false; // scratchLimit_ 是被磁碟剩餘空間壓下來的（超過時是空間不夠，不是太大）
    uint64_t freeAtStart_ = 0;         // scratchLimitIsSpace_ 時：當時磁碟剩的空間
    bool anyEncrypted_ = false;
    bool encryptedOk_ = false;         // 有加密項目完整解出來了（密碼是對的）
    int32_t firstFailure_ = MP_ARC_OK; // 第一個失敗的代碼；MP_ARC_OK = 每一項都成功
};

} // namespace

LibraryLoad loadArchiveLibrary(const std::wstring& dllPath) {
    std::lock_guard<std::mutex> lock(g_libMutex);
    LibraryLoad result;
    if (g_lib) {
        result.status = LibraryLoad::Ok;
        return result;
    }
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        result.status = LibraryLoad::FileMissing;
        result.systemError = GetLastError();
        return result;
    }
    // 檔案在但不是能載入的 DLL（壞掉、位元數不對）時，Windows 預設會自己跳一個「映像錯誤」的系統對話框。
    // 關掉它（SEM_FAILCRITICALERRORS）：載入失敗由我們自己說明原因。載完就還原。VM 桌面確認過不再跳系統對話框。
    const UINT oldMode = SetErrorMode(SEM_FAILCRITICALERRORS);
    SetErrorMode(oldMode | SEM_FAILCRITICALERRORS);
    try {
        g_lib = std::make_shared<bit7z::Bit7zLibrary>(bit7z::to_tstring(dllPath));
        result.status = LibraryLoad::Ok;
    } catch (const bit7z::BitException& e) {
        result.status = LibraryLoad::LoadFailed;
        const HRESULT hr = e.hresultCode();
        result.systemError = HRESULT_FACILITY(hr) == FACILITY_WIN32 ? static_cast<unsigned long>(HRESULT_CODE(hr)) : static_cast<unsigned long>(hr);
    }
    SetErrorMode(oldMode);
    return result;
}

bool archiveLibraryLoaded() { return library() != nullptr; }

const wchar_t* archiveFailureMessage(ArchiveFailure reason) {
    switch (reason) {
    case ArchiveFailure::None: return L"";
    case ArchiveFailure::InvalidArchive: return trKey(L"not a supported archive");
    case ArchiveFailure::DataError: return trKey(L"The data in the archive is damaged");
    case ArchiveFailure::CrcError: return trKey(L"The checksum does not match (the archive is damaged)");
    case ArchiveFailure::HeadersError: return trKey(L"The archive headers are damaged");
    case ArchiveFailure::UnexpectedEnd: return trKey(L"The archive is incomplete");
    case ArchiveFailure::UnsupportedMethod: return trKey(L"The archive uses a compression method that is not supported");
    case ArchiveFailure::CannotCreateFolder: return trKey(L"Cannot create the folder to unpack into");
    case ArchiveFailure::NoLibrary: return trKey(L"7z.dll is not loaded");
    case ArchiveFailure::NoPlugin: return trKey(L"No archive plugin is turned on");
    case ArchiveFailure::PluginMissingFile: return trKey(L"A file that the archive plugin needs is missing or cannot be loaded");
    case ArchiveFailure::System: return trKey(L"System error");
    case ArchiveFailure::Other: return trKey(L"Unknown error");
    }
    return L"";
}

bool isDiskFull(const ArchiveError& e) {
    return e.reason == ArchiveFailure::System && (e.systemError == ERROR_DISK_FULL || e.systemError == ERROR_HANDLE_DISK_FULL);
}

uint64_t archiveReserveBytes(int reserveGB) {
    return std::max(static_cast<uint64_t>(reserveGB > 0 ? reserveGB : 0) << 30, kArchiveMinReserveBytes);
}

bool looksLikeArchive(const std::wstring& path) { return static_cast<bool>(probeArchivePlugins(path)); }

bool isArchiveEntrySkipped(const std::wstring& relPath) {
    size_t pos = 0;
    while (pos <= relPath.size()) {
        size_t end = relPath.find_first_of(L"/\\", pos);
        std::wstring part = relPath.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
        if (!part.empty()) {
            if (part[0] == L'.') return true;
            if (_wcsicmp(part.c_str(), L"__MACOSX") == 0) return true;
            if (_wcsicmp(part.c_str(), L"Thumbs.db") == 0) return true;
            if (_wcsicmp(part.c_str(), L"desktop.ini") == 0) return true;
        }
        if (end == std::wstring::npos) break;
        pos = end + 1;
    }
    return false;
}

std::wstring sniffImageExtension(const std::wstring& path) {
    const ImageFormat format = detectImageFormat(path);
    if (askPluginsFirst(format)) // 和開檔同一個順序（TIFF 檔頭的可能是 DNG）
        if (PluginMatch m = matchPluginFile(path)) return m.extension();
    if (const ImageFormatInfo* f = imageFormatInfo(format)) return f->extensions.front();
    return L"";
}

ArchiveError extractAll(const std::wstring& archivePath, const std::wstring& destDir) {
    auto lib = library();
    if (!lib) return errorOf(ArchiveFailure::NoLibrary);
    if (!createDirectories(destDir)) return errorOf(ArchiveFailure::CannotCreateFolder);
    try {
        bit7z::BitArchiveReader reader(*lib, bit7z::to_tstring(archivePath), bit7z::BitFormat::Auto);
        reader.extractTo(bit7z::to_tstring(destDir));
        return {};
    } catch (const bit7z::BitException& e) {
        return errorOf(e);
    }
}

ArchiveStatus testPassword(const std::wstring& archivePath, const std::wstring& password) {
    ArchivePluginMatch plugin = matchArchivePlugin(archivePath);
    if (!plugin) return anyArchivePlugin() ? ArchiveStatus::NotArchive : ArchiveStatus::NoPlugin;
    PluginArchive archive(std::move(plugin), archivePath);
    HostSink sink;
    MpArchiveError err;
    // 不給暫存資料夾：只是看一下。有外層的格式（.tar.gz）這時只看得到外層，它本來就沒有加密。
    int32_t rc = archive.open(password, L"", 0, sink, err);
    if (rc == MP_ARC_NEED_PASSWORD || rc == MP_ARC_WRONG_PASSWORD)
        return password.empty() ? ArchiveStatus::NeedPassword : ArchiveStatus::WrongPassword;
    if (rc != MP_ARC_OK) return ArchiveStatus::NotArchive;
    // 挑一個加密項目試解：solid 的區塊要從頭解，第一個最便宜；其他的挑最小的。
    const bool solid = archive.solid();
    bool found = false;
    uint32_t pick = 0;
    uint64_t pickSize = 0;
    sink.entry = [&](uint32_t index, const MpArchiveEntry& e) {
        if (!(e.flags & MP_ARC_ENTRY_ENCRYPTED)) return;
        if (found && (solid || e.size >= pickSize)) return;
        pick = index;
        pickSize = e.size;
        found = true;
    };
    rc = archive.list(sink, err);
    sink.entry = nullptr;
    if (rc != MP_ARC_OK || sink.failed) return ArchiveStatus::Failed;
    if (!found) return ArchiveStatus::Ok;
    if (password.empty()) return ArchiveStatus::NeedPassword;
    rc = archive.test(pick, sink, err);
    if (rc == MP_ARC_OK) return ArchiveStatus::Ok;
    return isPasswordCode(rc) ? ArchiveStatus::WrongPassword : ArchiveStatus::Failed;
}

ArchiveResult extractImages(const std::wstring& archivePath, const std::wstring& destDir, const ExtractOptions& opt) {
    ArchivePluginMatch plugin = matchArchivePlugin(archivePath);
    if (!plugin) {
        // 沒有 plugin 認：有壓縮檔 plugin 在，就是「不是壓縮檔」；一個都沒有，是沒有 plugin。
        const bool any = anyArchivePlugin();
        ArchiveResult r;
        r.status = any ? ArchiveStatus::NotArchive : ArchiveStatus::NoPlugin;
        r.error = errorOf(any ? ArchiveFailure::InvalidArchive : ArchiveFailure::NoPlugin);
        return r;
    }
    return ImageExtraction(std::move(plugin), archivePath, destDir, opt).run();
}

int findPassword(const std::wstring& archivePath, const std::vector<std::wstring>& passwords, const PasswordHooks& hooks,
                 bool& cancelled) {
    cancelled = false;
    const int total = static_cast<int>(passwords.size());
    auto wantsCancel = [&] { return hooks.cancelled && hooks.cancelled(); };
    for (int i = 0; i < total; ++i) {
        if (wantsCancel()) break;
        if (hooks.onTry) hooks.onTry(i + 1, total);
        if (testPassword(archivePath, passwords[static_cast<size_t>(i)]) == ArchiveStatus::Ok) return i;
    }
    // 沒有一個對。試的途中（包括試最後一個的時候）按了取消，要算取消，不是「都不對」。
    cancelled = wantsCancel();
    return -1;
}

PasswordExtract extractWithPasswords(const std::wstring& archivePath, const std::wstring& destDir, const ExtractOptions& opt,
                                     const std::vector<std::wstring>& passwords, const PasswordHooks& hooks) {
    PasswordExtract out;
    out.result = extractImages(archivePath, destDir, opt);
    if (out.result.status != ArchiveStatus::NeedPassword || passwords.empty()) {
        if (out.result.usable()) out.password = opt.password;
        return out;
    }
    removeDirectoryRecursive(destDir);
    bool cancelled = false;
    const int hit = findPassword(archivePath, passwords, hooks, cancelled);
    if (cancelled) {
        out.result.status = ArchiveStatus::Cancelled;
        return out;
    }
    out.listTried = true;
    if (hit < 0) return out; // NeedPassword：列表裡沒有對的
    ExtractOptions withPassword = opt;
    withPassword.password = passwords[static_cast<size_t>(hit)];
    out.result = extractImages(archivePath, destDir, withPassword);
    out.password = withPassword.password;
    return out;
}

} // namespace mp
