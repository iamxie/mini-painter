// 測試用的 plugin（mp_test_plugin.dll）：讀圖與壓縮檔兩類都有。測試把它複製成 plugins\<id>\<id>.dll，需要時改寫資訊資源。
// 介面 v1、v2、v3 都講：主程式照資訊的 api= 傳版本進來，回那一版的函式表（同一組函式）。
//
// ---- 讀圖 ----
// 檔案格式（小端序，24 bytes 檔頭）：
//   0..7   "MPTEST1\0"（格式 0，.mpt）或 "MPTEST2\0"（格式 1，.mpt2 / .mpu）
//          "MPTESTL\0"：第 100 byte 是 'L' 才認（格式 0）—— 要看到整個檔（v2）才認得出來
//          "II*\0"（TIFF 檔頭）：第 100 起是 "MPTIFF" 才認（格式 1），像 DNG 一樣藏在 TIFF 裡
//          "....ftyp"（HEIF 檔頭）：第 100 起是一份完整的 24 bytes 檔頭、開頭 "MPHEIF\0\0" 才認（格式 1），
//          像自帶解碼器的 HEIC plugin；寬高、指令、顏色從那一份讀
//   8..11  寬   12..15 高   16 指令   17..20 B G R A   21..23 不用
// 指令（decode）：'O' 照寬高填顏色；'D' 同 'O' 再給 300 × 150 dpi；'E' 回 MP_ERR_CORRUPT 加說明；
//   'N' 回成功但沒配置；'A' 寫入 NULL（存取違規）；'F' __fastfail；'W' 睡 30 秒再成功（給「主程式別的執行緒當掉」的測試）。
// 指令（readSize）：'a' 存取違規；'z' 回 MP_ERR_CORRUPT。指令（probe）：'P' 存取違規。
// DLL 檔名含 "badapi" 時回報的介面版本是 999；含 "nullentry" 時兩個入口函式都回 NULL。
//
// ---- 壓縮檔（介面 v3）----
// 假的壓縮檔是一個文字檔（UTF-8，一行一個設定），第一行是 "MPARC"。裡面寫的是「plugin 要怎麼表現」：
//   header=<密碼>      檔頭加密：open 沒給密碼回 NEED_PASSWORD，給錯回 WRONG_PASSWORD
//   password=<密碼>    內容加密的項目（旗標 enc）要這個密碼；不對時 extract 回報 DATA_ERROR、test 回 CRC_ERROR
//   open=<代碼>[:說明] open 直接回這個代碼（13 = MISSING_FILE…），說明放進 message
//   list=<代碼>        list 回報完項目之後回這個代碼
//   extract=<代碼>     extract 做完之後回這個代碼
//   solid              回報 MP_ARC_SOLID
//   scratch            open 在暫存資料夾寫一個 16 bytes 的檔（沒給暫存資料夾就不寫）；超過 scratchLimit 回 TOO_LARGE
//   ticks=<n>          open 與 extract 開始時各呼叫 progress n 次（回 0 就回 CANCELLED）
//   crash=<open|list|extract|test>  在那個函式裡存取違規
//   entry=<路徑>|<宣稱的大小>|<旗標>|<內容>
//       旗標用逗號分隔：enc（加密）、fail=<代碼>（寫一半再回報這個代碼）、sys=<n>（回報時帶的系統錯誤碼）、
//       nofile（回報成功但不寫檔）、silent（寫了檔但不回報）、dup（list 時回報兩次）
//       內容：PNG = 一個 PNG 檔頭（8 bytes）；其他照字面寫進檔
// 項目的編號是 entry= 行的順序（從 0）乘 10（確認主程式不把編號當成連續的）。
#include <windows.h>

#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <new>
#include <string>
#include <vector>

#include "plugins/sdk/mpainter_plugin.h"

#pragma warning(disable : 4702) // 故意當掉之後的 return 走不到

extern "C" IMAGE_DOS_HEADER __ImageBase;

struct MpArchive {
    struct Entry {
        std::wstring path;
        uint64_t size = 0;
        bool enc = false, nofile = false, silent = false, dup = false;
        int32_t fail = MP_ARC_OK;
        uint32_t sys = 0;
        std::string content;
    };
    std::vector<Entry> entries;
    std::wstring password;      // 內容加密的密碼
    std::wstring given;         // open 時給的密碼
    int32_t listCode = MP_ARC_OK, extractCode = MP_ARC_OK;
    int ticks = 0;
    std::string crashIn;
    bool solid = false;
};

namespace {

constexpr size_t kHeader = 24;

int32_t readI32(const uint8_t* p) {
    return static_cast<int32_t>(static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                                (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24));
}

void crash() {
    volatile int* p = nullptr;
    *p = 1;
}

constexpr size_t kHeifRecord = 100;

bool isHeifFake(const uint8_t* data, size_t size) {
    return size >= kHeifRecord + kHeader && std::memcmp(data + 4, "ftyp", 4) == 0 &&
           std::memcmp(data + kHeifRecord, "MPHEIF\0\0", 8) == 0;
}

// 寬高、指令、顏色從哪裡讀：HEIF 檔頭的假檔在第 100 byte，其他在開頭。
const uint8_t* recordOf(const uint8_t* data, size_t size) { return isHeifFake(data, size) ? data + kHeifRecord : data; }

int32_t probe(const uint8_t* data, size_t size) {
    if (size >= 17 && data[16] == 'P' && std::memcmp(data, "MPTEST", 6) == 0) crash();
    if (size < 8) return -1;
    if (std::memcmp(data, "MPTEST1\0", 8) == 0) return 0;
    if (std::memcmp(data, "MPTEST2\0", 8) == 0) return 1;
    if (std::memcmp(data, "MPTESTL\0", 8) == 0) return size > 100 && data[100] == 'L' ? 0 : -1;
    if (std::memcmp(data, "II*\0", 4) == 0) return size >= 106 && std::memcmp(data + 100, "MPTIFF", 6) == 0 ? 1 : -1;
    if (std::memcmp(data + 4, "ftyp", 4) == 0) return isHeifFake(data, size) ? 1 : -1;
    return -1;
}

int32_t readSize(int32_t, const uint8_t* data, size_t size, int32_t* width, int32_t* height) {
    if (size < kHeader) return MP_ERR_CORRUPT;
    data = recordOf(data, size);
    if (data[16] == 'a') crash();
    if (data[16] == 'z') return MP_ERR_CORRUPT;
    *width = readI32(data + 8);
    *height = readI32(data + 12);
    return MP_OK;
}

int32_t decode(int32_t, const uint8_t* data, size_t size, const MpHost* host, MpDecodeInfo* info) {
    if (size < kHeader) {
        strcpy_s(info->message, sizeof(info->message), "file too short");
        return MP_ERR_CORRUPT;
    }
    data = recordOf(data, size);
    const uint8_t cmd = data[16];
    switch (cmd) {
    case 'E': strcpy_s(info->message, sizeof(info->message), "test failure"); return MP_ERR_CORRUPT;
    case 'N': return MP_OK;
    case 'A': crash(); return MP_ERR_INTERNAL;
    case 'F': __fastfail(7); // FAST_FAIL_FATAL_APP_EXIT
    case 'W': Sleep(30000); break;
    default: break;
    }
    const int32_t w = readI32(data + 8), h = readI32(data + 12);
    uint8_t* px = host->allocImage(host->context, w, h);
    if (!px) return MP_ERR_OUT_OF_MEMORY;
    for (int64_t i = 0; i < static_cast<int64_t>(w) * h; ++i) std::memcpy(px + i * 4, data + 17, 4);
    if (cmd == 'D') {
        info->dpiX = 300;
        info->dpiY = 150;
    }
    return MP_OK;
}

const MpPluginFuncs kFuncs = {MP_PLUGIN_API_VERSION, probe, readSize, decode};
const MpPluginFuncs kFuncsV2 = {2, probe, readSize, decode};
const MpPluginFuncs kFuncsV1 = {1, probe, readSize, decode};
const MpPluginFuncs kBadApiFuncs = {999, probe, readSize, decode};

bool nameContains(const wchar_t* part) {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), path, MAX_PATH);
    const wchar_t* name = wcsrchr(path, L'\\');
    return wcsstr(name ? name : path, part) != nullptr;
}

// ---- 壓縮檔 ----

const char kArcMagic[] = "MPARC";
const char kPngHead[] = "\x89PNG\r\n\x1a\n";

std::wstring widen(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &out[0], n);
    return out;
}

bool readWholeFile(const wchar_t* path, std::string& out) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) out.append(buf, got);
    CloseHandle(h);
    return true;
}

bool writeWholeFile(const std::wstring& path, const char* data, size_t size) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const bool ok = WriteFile(h, data, static_cast<DWORD>(size), &wrote, nullptr) && wrote == size;
    CloseHandle(h);
    return ok;
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t p = 0;
    while (true) {
        const size_t q = s.find(sep, p);
        out.push_back(s.substr(p, q == std::string::npos ? std::string::npos : q - p));
        if (q == std::string::npos) break;
        p = q + 1;
    }
    return out;
}

// "entry=" 那一行等號後面的部分。
MpArchive::Entry parseEntry(const std::string& value) {
    MpArchive::Entry e;
    const std::vector<std::string> f = split(value, '|');
    e.path = widen(f[0]);
    if (f.size() > 1) e.size = std::strtoull(f[1].c_str(), nullptr, 10);
    if (f.size() > 2)
        for (const std::string& flag : split(f[2], ',')) {
            if (flag == "enc") e.enc = true;
            else if (flag == "nofile") e.nofile = true;
            else if (flag == "silent") e.silent = true;
            else if (flag == "dup") e.dup = true;
            else if (flag.rfind("fail=", 0) == 0) e.fail = std::atoi(flag.c_str() + 5);
            else if (flag.rfind("sys=", 0) == 0) e.sys = static_cast<uint32_t>(std::strtoul(flag.c_str() + 4, nullptr, 10));
        }
    if (f.size() > 3) e.content = f[3] == "PNG" ? std::string(kPngHead, 8) : f[3];
    return e;
}

int32_t arcProbe(const wchar_t*, const uint8_t* head, size_t size) {
    return size >= 5 && std::memcmp(head, kArcMagic, 5) == 0 ? 1 : 0;
}

// progress 呼叫 n 次；被取消回 false。
bool tick(const MpArchiveHost* host, int n) {
    for (int i = 0; i < n; ++i)
        if (!host->progress(host->context, static_cast<uint64_t>(i), static_cast<uint64_t>(n))) return false;
    return true;
}

int32_t arcOpen(const MpArchiveOpen* args, const MpArchiveHost* host, MpArchive** archive, MpArchiveInfo* info, MpArchiveError* err) {
    std::string text;
    if (!readWholeFile(args->path, text)) {
        err->systemError = GetLastError();
        return MP_ARC_SYSTEM;
    }
    if (text.compare(0, 5, kArcMagic) != 0) return MP_ARC_NOT_ARCHIVE;
    MpArchive* a = new (std::nothrow) MpArchive;
    if (!a) return MP_ARC_OUT_OF_MEMORY;
    a->given = args->password ? args->password : L"";
    std::wstring header;
    bool haveHeader = false, scratch = false;
    int32_t openCode = MP_ARC_OK;
    for (std::string line : split(text, '\n')) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        const std::string key = line.substr(0, eq), value = eq == std::string::npos ? "" : line.substr(eq + 1);
        if (key == "header") { header = widen(value); haveHeader = true; }
        else if (key == "password") a->password = widen(value);
        else if (key == "open") {
            const size_t colon = value.find(':');
            openCode = std::atoi(value.c_str());
            if (colon != std::string::npos) strncpy_s(err->message, value.c_str() + colon + 1, _TRUNCATE);
        } else if (key == "list") a->listCode = std::atoi(value.c_str());
        else if (key == "extract") a->extractCode = std::atoi(value.c_str());
        else if (key == "solid") a->solid = true;
        else if (key == "scratch") scratch = true;
        else if (key == "ticks") a->ticks = std::atoi(value.c_str());
        else if (key == "crash") a->crashIn = value;
        else if (key == "entry") a->entries.push_back(parseEntry(value));
    }
    auto fail = [&](int32_t code) {
        delete a;
        return code;
    };
    if (a->crashIn == "open") crash();
    if (openCode != MP_ARC_OK) return fail(openCode);
    if (haveHeader && a->given != header) return fail(a->given.empty() ? MP_ARC_NEED_PASSWORD : MP_ARC_WRONG_PASSWORD);
    if (!tick(host, a->ticks)) return fail(MP_ARC_CANCELLED);
    if (scratch && args->scratchDir) {
        if (args->scratchLimit < 16) return fail(MP_ARC_TOO_LARGE);
        CreateDirectoryW(args->scratchDir, nullptr);
        writeWholeFile(std::wstring(args->scratchDir) + L"\\probe.bin", "0123456789abcdef", 16);
    }
    info->flags = a->solid ? MP_ARC_SOLID : 0;
    *archive = a;
    return MP_ARC_OK;
}

uint32_t indexOf(size_t position) { return static_cast<uint32_t>(position) * 10; }

int32_t arcList(MpArchive* a, const MpArchiveHost* host, MpArchiveError*) {
    if (a->crashIn == "list") crash();
    for (size_t i = 0; i < a->entries.size(); ++i) {
        const MpArchive::Entry& e = a->entries[i];
        const MpArchiveEntry entry{e.path.c_str(), e.size, e.enc ? MP_ARC_ENTRY_ENCRYPTED : 0u};
        host->entry(host->context, indexOf(i), &entry);
        if (e.dup) host->entry(host->context, indexOf(i), &entry);
    }
    return a->listCode;
}

int32_t arcExtract(MpArchive* a, const wchar_t* destDir, const MpArchiveWant* wants, size_t count, const MpArchiveHost* host,
                   MpArchiveError* err) {
    if (a->crashIn == "extract") crash();
    if (!tick(host, a->ticks)) return MP_ARC_CANCELLED;
    for (size_t i = 0; i < count; ++i) {
        const size_t position = wants[i].index / 10;
        if (wants[i].index % 10 != 0 || position >= a->entries.size()) {
            host->done(host->context, wants[i].index, MP_ARC_INTERNAL, 0);
            continue;
        }
        const MpArchive::Entry& e = a->entries[position];
        const std::wstring path = std::wstring(destDir) + L"\\" + wants[i].fileName;
        if (e.enc && a->given != a->password) { // 錯的密碼解出來是亂碼：寫了一點才發現
            writeWholeFile(path, "garbage", 7);
            if (!err->message[0]) strcpy_s(err->message, "wrong password looks like damaged data");
            host->done(host->context, wants[i].index, MP_ARC_DATA_ERROR, 0);
            continue;
        }
        if (e.fail != MP_ARC_OK) {
            writeWholeFile(path, e.content.data(), e.content.size() / 2);
            if (!err->message[0]) strcpy_s(err->message, "entry failed on purpose");
            host->done(host->context, wants[i].index, e.fail, e.sys);
            continue;
        }
        if (!e.nofile) writeWholeFile(path, e.content.data(), e.content.size());
        if (!e.silent) host->done(host->context, wants[i].index, MP_ARC_OK, 0);
        if (!host->progress(host->context, i + 1, count)) return MP_ARC_CANCELLED;
    }
    return a->extractCode;
}

int32_t arcTest(MpArchive* a, uint32_t index, const MpArchiveHost*, MpArchiveError*) {
    if (a->crashIn == "test") crash();
    const size_t position = index / 10;
    if (index % 10 != 0 || position >= a->entries.size()) return MP_ARC_INTERNAL;
    const MpArchive::Entry& e = a->entries[position];
    if (e.enc && a->given != a->password) return MP_ARC_CRC_ERROR;
    return e.fail;
}

void arcClose(MpArchive* a) { delete a; }

const MpArchiveFuncs kArchiveFuncs = {MP_PLUGIN_API_VERSION, arcProbe, arcOpen, arcList, arcExtract, arcTest, arcClose};
const MpArchiveFuncs kBadApiArchiveFuncs = {999, arcProbe, arcOpen, arcList, arcExtract, arcTest, arcClose};

} // namespace

MP_PLUGIN_EXPORT const MpPluginFuncs* mpPluginGetFuncs(uint32_t hostApiVersion) {
    if (nameContains(L"nullentry")) return nullptr;
    if (nameContains(L"badapi")) return &kBadApiFuncs;
    if (hostApiVersion == 1) return &kFuncsV1;
    if (hostApiVersion == 2) return &kFuncsV2;
    return hostApiVersion == MP_PLUGIN_API_VERSION ? &kFuncs : nullptr;
}

MP_PLUGIN_EXPORT const MpArchiveFuncs* mpArchiveGetFuncs(uint32_t hostApiVersion) {
    if (nameContains(L"nullentry")) return nullptr;
    if (nameContains(L"badapi")) return &kBadApiArchiveFuncs;
    return hostApiVersion == MP_PLUGIN_API_VERSION ? &kArchiveFuncs : nullptr;
}
