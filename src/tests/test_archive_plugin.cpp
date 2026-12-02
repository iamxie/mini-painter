// 壓縮檔 plugin 介面的主程式那一半（core/Archive、core/Plugins）：用測試 plugin 的假壓縮檔格式（MPARC，
// src/tests/plugin/test_plugin.cpp）指定 plugin 怎麼表現，看主程式怎麼判斷。真的 7z.dll 那一半在 test_archive.cpp。
#include <catch2/catch_test_macros.hpp>

#include <windows.h>

#include <string>
#include <vector>

#include "core/Archive.h"
#include "core/FolderNav.h"
#include "core/PathUtil.h"
#include "core/PluginManifest.h"
#include "core/Plugins.h"
#include "core/Shelf.h"
#include "core/TempDir.h"
#include "test_util.h"

using namespace mp;
using namespace mp::test;

namespace {

const char kArchiveManifest[] = "api=3\nname=Fake archive\nversion=1\narchive=MP archive|.mparc\n";

// 測試 plugin 複製成 <pluginsDir>\<id>\<id>.dll 並換掉資訊資源。source 空的 = mp_test_plugin.dll。
std::wstring installPlugin(const std::wstring& pluginsDir, const std::wstring& id, const std::string& manifest,
                           const std::wstring& source = L"") {
    const std::wstring dir = pluginsDir + L"\\" + id;
    createDirectories(dir);
    const std::wstring dll = dir + L"\\" + id + L".dll";
    REQUIRE(CopyFileW((source.empty() ? exeDir() + L"mp_test_plugin.dll" : source).c_str(), dll.c_str(), FALSE));
    HANDLE h = BeginUpdateResourceW(dll.c_str(), FALSE);
    REQUIRE(h != nullptr);
    REQUIRE(UpdateResourceW(h, RT_RCDATA, L"MPAINTER_PLUGIN", MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
                            const_cast<char*>(manifest.data()), static_cast<DWORD>(manifest.size())));
    REQUIRE(EndUpdateResourceW(h, FALSE));
    return dll;
}

std::vector<PluginLoadResult> activateAll(const std::wstring& pluginsDir) {
    auto entries = scanPlugins(pluginsDir);
    std::vector<std::wstring> ids;
    for (const auto& e : entries) ids.push_back(e.id);
    std::vector<PluginLoadResult> results;
    setActivePlugins(loadPlugins(entries, ids, results));
    return results;
}

// 一個測試用的資料夾，裡面裝好假的壓縮檔 plugin（id 是 mparc）並設成生效中的。回傳資料夾。
std::wstring setUp(const wchar_t* name) {
    const std::wstring root = freshDir((std::wstring(L"arcplugin_") + name).c_str());
    installPlugin(root + L"\\plugins", L"mparc", kArchiveManifest);
    const auto results = activateAll(root + L"\\plugins");
    REQUIRE(results.size() == 1);
    REQUIRE(results[0].error == PluginLoadError::None);
    return root;
}

// 寫一個假壓縮檔：第一行 MPARC，後面是 lines。
std::wstring arc(const std::wstring& path, const std::string& lines) {
    writeBytes(path, "MPARC\n" + lines);
    return path;
}

bool isFile(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

} // namespace

TEST_CASE("壓縮檔 plugin 的資訊：archive= 行、只有 archive 也合格、api 2 不能有 archive") {
    PluginManifest m;
    std::wstring problem;
    REQUIRE(parsePluginManifest("api=3\nname=A\nversion=1\nformat=Img|.img\narchive=Tar|.TAR;.cbt\narchive=Gz|.gz\n", m, problem));
    REQUIRE(m.formats.size() == 1);
    REQUIRE(m.archives.size() == 2);
    CHECK(m.archives[0].name == L"Tar");
    CHECK(m.archives[0].extensions == std::vector<std::wstring>{L".tar", L".cbt"});
    CHECK(m.archives[1].extensions == std::vector<std::wstring>{L".gz"});

    REQUIRE(parsePluginManifest(kArchiveManifest, m, problem));
    CHECK(m.formats.empty());
    CHECK(m.archives.size() == 1);

    CHECK_FALSE(parsePluginManifest("api=2\nname=A\nversion=1\narchive=Tar|.tar\n", m, problem));
    CHECK(problem.find(L"archive lines need api 3") != std::wstring::npos);
    CHECK_FALSE(parsePluginManifest("api=3\nname=A\nversion=1\narchive=Tar .tar\n", m, problem));
    CHECK(problem.find(L"archive line has no '|'") != std::wstring::npos);
    CHECK_FALSE(parsePluginManifest("api=3\nname=A\nversion=1\n", m, problem));
    CHECK(problem == L"no format");
}

TEST_CASE("壓縮檔 plugin 的載入：副檔名分兩類、一個 DLL 兩類都是、入口函式不對的回報原因、兩類之間也算衝突") {
    const std::wstring dir = freshDir(L"arcplugin_load");
    installPlugin(dir, L"arc", kArchiveManifest);
    installPlugin(dir, L"both", "api=3\nname=Both\nversion=1\nformat=MPTEST image|.mpt\narchive=Other archive|.mpb\n");
    installPlugin(dir, L"nullentry", "api=3\nname=N\nversion=1\narchive=N|.nul\n");
    installPlugin(dir, L"badapi", "api=3\nname=B\nversion=1\narchive=B|.bad\n");
    installPlugin(dir, L"noexport", "api=3\nname=E\nversion=1\narchive=E|.noe\n", dllPath()); // 7z.dll：沒有 mpArchiveGetFuncs
    installPlugin(dir, L"imgonly", "api=3\nname=I\nversion=1\nformat=MPTEST other|.mpt2\n");

    auto entries = scanPlugins(dir);
    std::vector<PluginLoadResult> results;
    auto set = loadPlugins(entries, {L"arc", L"both", L"nullentry", L"badapi", L"noexport", L"imgonly"}, results);
    auto errorOf = [&](const wchar_t* id) {
        for (const auto& r : results)
            if (r.id == id) return r.error;
        return PluginLoadError::BadManifest;
    };
    CHECK(errorOf(L"arc") == PluginLoadError::None);
    CHECK(errorOf(L"both") == PluginLoadError::None);
    CHECK(errorOf(L"imgonly") == PluginLoadError::None);
    CHECK(errorOf(L"nullentry") == PluginLoadError::Incompatible);
    CHECK(errorOf(L"badapi") == PluginLoadError::Incompatible);
    CHECK(errorOf(L"noexport") == PluginLoadError::NoEntry);
    REQUIRE(set->plugins().size() == 3);

    setActivePlugins(set);
    CHECK(isArchiveExtension(L".MPARC"));
    CHECK(isArchiveExtension(L".mpb"));
    CHECK_FALSE(isArchiveExtension(L".mpt"));  // 圖片格式
    CHECK_FALSE(isArchiveExtension(L".zip"));  // 隨附的 sevenzip 這裡沒啟用
    CHECK(isSupportedExtension(L".mpt"));
    CHECK_FALSE(isSupportedExtension(L".mparc")); // 壓縮檔不是圖片
    CHECK(archiveExtensions() == std::vector<std::wstring>{L".mparc", L".mpb"});
    CHECK(pluginExtensions() == std::vector<std::wstring>{L".mpt", L".mpt2"});
    const PluginSet::Plugin* both = set->archivePluginForExtension(L".mpb");
    REQUIRE(both);
    CHECK(both->id == L"both");
    CHECK(both->funcs != nullptr);
    CHECK(both->archiveFuncs != nullptr);
    CHECK(set->archivePluginForExtension(L".mparc")->funcs == nullptr); // 只有壓縮檔那一類
    CHECK(set->pluginForExtension(L".mpt2")->archiveFuncs == nullptr);  // 只有讀圖那一類

    // 同一個副檔名，一個當圖片、一個當壓縮檔：一樣是衝突。
    const std::wstring clash = freshDir(L"arcplugin_clash");
    installPlugin(clash, L"a", "api=3\nname=A\nversion=1\nformat=A|.same\n");
    installPlugin(clash, L"b", "api=3\nname=B\nversion=1\narchive=B|.same;.onlyb\n");
    const auto conflicts = findPluginConflicts(scanPlugins(clash), {L"a", L"b"});
    REQUIRE(conflicts.size() == 1);
    CHECK(conflicts[0].extension == L".same");
    CHECK(conflicts[0].ids == std::vector<std::wstring>{L"a", L"b"});
}

TEST_CASE("壓縮檔 plugin：副檔名沒人認的檔看檔頭（probe）；classifyPath 與書架跟著 plugin") {
    const std::wstring root = setUp(L"probe");
    const std::wstring renamed = arc(root + L"\\book.bin", "entry=a.png|3|-|abc\n");
    const std::wstring byExt = arc(root + L"\\shelf\\b.mparc", "entry=a.png|3|-|abc\n");
    writeBytes(root + L"\\shelf\\notes.txt", "hello");
    writePng(root + L"\\x.png", 2, 2);

    CHECK(looksLikeArchive(renamed));
    CHECK_FALSE(looksLikeArchive(root + L"\\shelf\\notes.txt"));
    CHECK_FALSE(looksLikeArchive(root + L"\\x.png"));
    CHECK_FALSE(looksLikeArchive(root + L"\\missing.bin"));
    CHECK(classifyPath(renamed) == PathKind::Archive);
    CHECK(classifyPath(byExt) == PathKind::Archive);
    CHECK(classifyPath(root + L"\\x.png") == PathKind::Image);
    CHECK(listBooks(root + L"\\shelf") == std::vector<std::wstring>{byExt});

    ArchiveResult r = extractImages(renamed, root + L"\\out", {});
    REQUIRE(r.status == ArchiveStatus::Ok);
    CHECK(r.names == std::vector<std::wstring>{L"a.png"});

    // 有壓縮檔 plugin、但沒有一個認這個檔：不是壓縮檔。
    ArchiveResult no = extractImages(root + L"\\x.png", root + L"\\out2", {});
    CHECK(no.status == ArchiveStatus::NotArchive);
    CHECK(no.error.reason == ArchiveFailure::InvalidArchive);
    CHECK_FALSE(exists(root + L"\\out2"));
    CHECK(testPassword(root + L"\\x.png", L"") == ArchiveStatus::NotArchive);
}

TEST_CASE("壓縮檔 plugin：挑圖片、略過規則、自然排序、序號檔名；編號不連續、反斜線、重複回報都沒事") {
    const std::wstring root = setUp(L"pick");
    // 編號是行的順序乘 10：0、10、20…
    const std::wstring a = arc(root + L"\\a.mparc",
                               "solid\n"
                               "entry=ch2\\1.png|4|-|c2p1\n"
                               "entry=ch1/10.png|5|dup|c1p10\n"
                               "entry=ch1/2.png|4|-|c1p2\n"
                               "entry=ch1/notes.txt|1|-|x\n"
                               "entry=__MACOSX/ch1/._2.png|4|-|junk\n"
                               "entry=cover.jpg|3|-|cov\n");
    ArchiveResult r = extractImages(a, root + L"\\out", {});
    REQUIRE(r.status == ArchiveStatus::Ok);
    CHECK(r.names == std::vector<std::wstring>{L"ch1/2.png", L"ch1/10.png", L"ch2/1.png", L"cover.jpg"});
    CHECK(r.files == std::vector<std::wstring>{root + L"\\out\\00001.png", root + L"\\out\\00002.png", root + L"\\out\\00003.png",
                                               root + L"\\out\\00004.jpg"});
    CHECK(readBytes(r.files[0]) == "c1p2");
    CHECK(readBytes(r.files[1]) == "c1p10");
    CHECK(readBytes(r.files[2]) == "c2p1");
    CHECK(readBytes(r.files[3]) == "cov");
    CHECK(r.expected == 4);
    CHECK(r.written == 4);
    CHECK(r.totalBytes == 16); // 重複回報的那一項只算一次
    CHECK(r.solid);
    CHECK(r.error.empty());
    CHECK_FALSE(exists(root + L"\\out\\00005.png"));
}

TEST_CASE("壓縮檔 plugin：一項失敗其他照開（Incomplete）；失敗的原因照代碼對應；全部失敗是 Failed") {
    const std::wstring root = setUp(L"fail");
    // CRC 錯：有翻譯的原因。
    ArchiveResult r = extractImages(arc(root + L"\\crc.mparc", "entry=1.png|4|-|aaaa\nentry=2.png|4|fail=5|bbbb\nentry=3.png|4|-|cccc\n"),
                                    root + L"\\o1", {});
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.names == std::vector<std::wstring>{L"1.png", L"3.png"});
    CHECK(r.expected == 3);
    CHECK(r.written == 2);
    CHECK(r.error.reason == ArchiveFailure::CrcError);
    CHECK_FALSE(exists(root + L"\\o1\\00002.png")); // 寫到一半的刪掉了

    // Windows 的錯誤：帶錯誤碼。
    r = extractImages(arc(root + L"\\sys.mparc", "entry=1.png|4|fail=12,sys=5|aaaa\nentry=2.png|4|-|bbbb\n"), root + L"\\o2", {});
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.error.reason == ArchiveFailure::System);
    CHECK(r.error.systemError == 5);

    // 其他：英文的除錯資訊（哪個 plugin、哪個函式、回了什麼、它的說明）。
    r = extractImages(arc(root + L"\\other.mparc", "entry=1.png|4|fail=14|aaaa\nentry=2.png|4|-|bbbb\n"), root + L"\\o3", {});
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.error.reason == ArchiveFailure::Other);
    CHECK(r.error.detail == L"mparc, archive extract returned 14: entry failed on purpose");

    // 第一個失敗決定原因。
    r = extractImages(arc(root + L"\\two.mparc", "entry=1.png|4|fail=7|aaaa\nentry=2.png|4|fail=5|bbbb\nentry=3.png|4|-|cccc\n"),
                      root + L"\\o4", {});
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.error.reason == ArchiveFailure::UnexpectedEnd);

    // 一張都沒有。
    r = extractImages(arc(root + L"\\all.mparc", "entry=1.png|4|fail=4|aaaa\nentry=2.png|4|fail=4|bbbb\n"), root + L"\\o5", {});
    CHECK(r.status == ArchiveStatus::Failed);
    CHECK(r.error.reason == ArchiveFailure::DataError);
    CHECK(r.files.empty());
    CHECK_FALSE(exists(root + L"\\o5")); // 自己建的、空的目標資料夾收掉了
}

TEST_CASE("壓縮檔 plugin：說成功卻沒寫檔、寫了檔卻沒回報，都當成失敗") {
    const std::wstring root = setUp(L"lies");
    ArchiveResult r = extractImages(arc(root + L"\\nofile.mparc", "entry=1.png|4|nofile|aaaa\nentry=2.png|4|-|bbbb\n"), root + L"\\o1", {});
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.names == std::vector<std::wstring>{L"2.png"});
    CHECK(r.error.reason == ArchiveFailure::Other);
    CHECK(r.error.detail.find(L"mparc, archive extract returned 14") == 0);

    r = extractImages(arc(root + L"\\silent.mparc", "entry=1.png|4|silent|aaaa\nentry=2.png|4|-|bbbb\n"), root + L"\\o2", {});
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.names == std::vector<std::wstring>{L"2.png"});
    CHECK_FALSE(exists(root + L"\\o2\\00001.png")); // 沒回報的那個檔不留
}

TEST_CASE("壓縮檔 plugin：整個呼叫失敗（list、extract）") {
    const std::wstring root = setUp(L"callfail");
    ArchiveResult r = extractImages(arc(root + L"\\list.mparc", "list=6\nentry=1.png|4|-|aaaa\n"), root + L"\\o1", {});
    CHECK(r.status == ArchiveStatus::Failed);
    CHECK(r.error.reason == ArchiveFailure::HeadersError);

    // extract 回了失敗，但每一項都已經回報成功、檔也都在：照開，不當成錯誤。
    r = extractImages(arc(root + L"\\ex1.mparc", "extract=14\nentry=1.png|4|-|aaaa\n"), root + L"\\o2", {});
    CHECK(r.status == ArchiveStatus::Ok);
    CHECK(r.error.empty());

    // extract 回了失敗，而且有一項沒回報。
    r = extractImages(arc(root + L"\\ex2.mparc", "extract=7\nentry=1.png|4|-|aaaa\nentry=2.png|4|silent|bbbb\n"), root + L"\\o3", {});
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.names == std::vector<std::wstring>{L"1.png"});
    CHECK(r.error.reason == ArchiveFailure::UnexpectedEnd);
}

TEST_CASE("壓縮檔 plugin：open 的結果（不是壓縮檔、缺檔案、太大、檔頭加密）") {
    const std::wstring root = setUp(L"open");
    ArchiveResult r = extractImages(arc(root + L"\\no.mparc", "open=1\n"), root + L"\\o1", {});
    CHECK(r.status == ArchiveStatus::NotArchive);
    CHECK(r.error.reason == ArchiveFailure::InvalidArchive);
    CHECK_FALSE(exists(root + L"\\o1"));

    r = extractImages(arc(root + L"\\dll.mparc", "open=13:helper.dll was not found next to the program\n"), root + L"\\o2", {});
    CHECK(r.status == ArchiveStatus::NotArchive);
    CHECK(r.error.reason == ArchiveFailure::PluginMissingFile); // 畫面上是一句有翻譯的，細節跟在括號裡
    CHECK(r.error.detail == L"mparc, archive open returned 13: helper.dll was not found next to the program");

    ExtractOptions small; // 上限小於磁碟剩餘空間：plugin 說暫存檔放不下時是「太大」，不是「空間不夠」
    small.maxTotalBytes = 1000;
    r = extractImages(arc(root + L"\\big.mparc", "open=10\n"), root + L"\\o3", small);
    CHECK(r.status == ArchiveStatus::TooLarge);

    const std::wstring hdr = arc(root + L"\\hdr.mparc", "header=sesame\nentry=1.png|4|-|aaaa\n");
    CHECK(extractImages(hdr, root + L"\\o4", {}).status == ArchiveStatus::NeedPassword);
    ExtractOptions wrong;
    wrong.password = L"nope";
    CHECK(extractImages(hdr, root + L"\\o5", wrong).status == ArchiveStatus::WrongPassword);
    ExtractOptions right;
    right.password = L"sesame";
    CHECK(extractImages(hdr, root + L"\\o6", right).status == ArchiveStatus::Ok);
    CHECK(testPassword(hdr, L"") == ArchiveStatus::NeedPassword);
    CHECK(testPassword(hdr, L"nope") == ArchiveStatus::WrongPassword);
    CHECK(testPassword(hdr, L"sesame") == ArchiveStatus::Ok);
}

TEST_CASE("壓縮檔 plugin：內容加密：沒密碼問、錯密碼拒、對密碼過；加密項目解成功過之後的損毀不算密碼錯") {
    const std::wstring root = setUp(L"enc");
    const std::wstring a = arc(root + L"\\e.mparc", "password=s3cret\nentry=1.png|4|-|plain\nentry=2.png|4|enc|aaaa\nentry=3.png|4|enc|bbbb\n");
    CHECK(extractImages(a, root + L"\\o1", {}).status == ArchiveStatus::NeedPassword);
    ExtractOptions wrong;
    wrong.password = L"nope";
    CHECK(extractImages(a, root + L"\\o2", wrong).status == ArchiveStatus::WrongPassword);
    ExtractOptions right;
    right.password = L"s3cret";
    ArchiveResult r = extractImages(a, root + L"\\o3", right);
    REQUIRE(r.status == ArchiveStatus::Ok);
    CHECK(r.files.size() == 3);

    CHECK(testPassword(a, L"") == ArchiveStatus::NeedPassword);
    CHECK(testPassword(a, L"nope") == ArchiveStatus::WrongPassword);
    CHECK(testPassword(a, L"s3cret") == ArchiveStatus::Ok);
    CHECK(testPassword(arc(root + L"\\p.mparc", "entry=1.png|4|-|plain\n"), L"anything") == ArchiveStatus::Ok);

    // 密碼對（第一個加密項目解出來了），後面一個加密項目資料壞掉：是損毀，不是密碼錯。
    const std::wstring damaged = arc(root + L"\\d.mparc", "password=pw\nentry=1.png|4|enc|aaaa\nentry=2.png|4|enc,fail=4|bbbb\n");
    ExtractOptions pw;
    pw.password = L"pw";
    r = extractImages(damaged, root + L"\\o4", pw);
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.names == std::vector<std::wstring>{L"1.png"});
    CHECK(r.error.reason == ArchiveFailure::DataError);

    // 沒加密的項目壞掉、加密的都沒問題：也不是密碼錯。
    const std::wstring mixed = arc(root + L"\\m.mparc", "password=pw\nentry=1.png|4|fail=5|aaaa\nentry=2.png|4|enc|bbbb\n");
    r = extractImages(mixed, root + L"\\o5", pw);
    REQUIRE(r.status == ArchiveStatus::Incomplete);
    CHECK(r.names == std::vector<std::wstring>{L"2.png"});

    // 密碼列表：試出來的那一個。
    PasswordExtract x = extractWithPasswords(a, root + L"\\o6", {}, {L"a", L"s3cret"});
    REQUIRE(x.result.status == ArchiveStatus::Ok);
    CHECK(x.password == L"s3cret");
    x = extractWithPasswords(a, root + L"\\o7", {}, {L"a", L"b"});
    CHECK(x.result.status == ArchiveStatus::NeedPassword);
    CHECK(x.listTried);
}

TEST_CASE("壓縮檔 plugin：沒有副檔名的項目看檔頭；大小上限；沒有圖片") {
    const std::wstring root = setUp(L"limits");
    ArchiveResult r = extractImages(arc(root + L"\\noext.mparc", "entry=cover|8|-|PNG\nentry=README|5|-|hello\nentry=2.png|4|-|aaaa\n"),
                                    root + L"\\o1", {});
    REQUIRE(r.status == ArchiveStatus::Ok);
    CHECK(r.names == std::vector<std::wstring>{L"2.png", L"cover"});
    CHECK(r.files == std::vector<std::wstring>{root + L"\\o1\\00001.png", root + L"\\o1\\00002.png"});
    CHECK(r.expected == 2);
    CHECK_FALSE(exists(root + L"\\o1\\00003")); // README 不是圖片：刪掉

    const std::wstring big = arc(root + L"\\big.mparc", "entry=1.png|600|-|aaaa\nentry=2.png|600|-|bbbb\n");
    ExtractOptions limited;
    limited.maxTotalBytes = 1000;
    r = extractImages(big, root + L"\\o2", limited);
    CHECK(r.status == ArchiveStatus::TooLarge);
    CHECK_FALSE(exists(root + L"\\o2"));

    CHECK(extractImages(arc(root + L"\\none.mparc", "entry=a.txt|1|-|x\n"), root + L"\\o3", {}).status == ArchiveStatus::NoImages);
    CHECK(extractImages(arc(root + L"\\empty.mparc", ""), root + L"\\o4", {}).status == ArchiveStatus::NoImages);
}

TEST_CASE("壓縮檔 plugin：暫存資料夾在目標資料夾底下，解完就刪；超過上限是 TooLarge") {
    const std::wstring root = setUp(L"scratch");
    const std::wstring a = arc(root + L"\\s.mparc", "scratch\nentry=1.png|4|-|aaaa\n");
    ArchiveResult r = extractImages(a, root + L"\\o1", {});
    REQUIRE(r.status == ArchiveStatus::Ok);
    CHECK(isFile(root + L"\\o1\\00001.png"));
    CHECK_FALSE(exists(root + L"\\o1\\_scratch"));

    ExtractOptions tiny; // plugin 的暫存檔要 16 bytes
    tiny.maxTotalBytes = 8;
    r = extractImages(a, root + L"\\o2", tiny);
    CHECK(r.status == ArchiveStatus::TooLarge);
    CHECK_FALSE(exists(root + L"\\o2"));

    // 只驗密碼時不給暫存資料夾：plugin 不寫檔也開得起來。
    CHECK(testPassword(a, L"") == ArchiveStatus::Ok);
}

TEST_CASE("壓縮檔 plugin：進度與取消（open 途中、extract 途中）") {
    const std::wstring root = setUp(L"cancel");
    const std::wstring a = arc(root + L"\\c.mparc", "ticks=5\nentry=1.png|4|-|aaaa\nentry=2.png|4|-|bbbb\n");
    int calls = 0;
    ExtractOptions ok;
    ok.progress = [&](uint64_t, uint64_t) { ++calls; return true; };
    ArchiveResult r = extractImages(a, root + L"\\o1", ok);
    REQUIRE(r.status == ArchiveStatus::Ok);
    CHECK(calls >= 10); // open 5 次、extract 5 次，再加每一項一次

    // open 途中取消。
    ExtractOptions atOpen;
    atOpen.progress = [](uint64_t, uint64_t) { return false; };
    CHECK(extractImages(a, root + L"\\o2", atOpen).status == ArchiveStatus::Cancelled);

    // extract 途中取消：open 的 5 次放行。
    int n = 0;
    ExtractOptions atExtract;
    atExtract.progress = [&](uint64_t, uint64_t) { return ++n <= 7; };
    CHECK(extractImages(a, root + L"\\o3", atExtract).status == ArchiveStatus::Cancelled);
}
