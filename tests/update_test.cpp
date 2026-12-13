// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

// Unit tests for the update path: picking the release package and its checksum out of a GitHub
// API response, SHA-256, and staging a package (copy, verify, extract). No network, no elevation.
// Run: build\Release\update_test.exe
#include <Windows.h>

#include <cstdio>
#include <string>

#include "release_assets.h"
#include "sha256.h"
#include "updater.h"

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do                                                                       \
    {                                                                        \
        if (!(cond))                                                         \
        {                                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);      \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

// One asset the way the GitHub API lists it: "digest" sits inside the object, after the nested
// "uploader" object and ahead of "browser_download_url". digest is passed with its quotes (or null).
static std::string Asset(const std::string& name, const std::string& digest)
{
    return "{\"url\":\"https://api.github.com/repos/o/r/releases/assets/1\",\"id\":1,\"name\":\"" + name +
           "\",\"label\":\"\",\"uploader\":{\"login\":\"o\",\"id\":2,\"url\":\"https://api.github.com/users/o\",\"site_admin\":false},"
           "\"content_type\":\"application/zip\",\"state\":\"uploaded\",\"size\":554327,\"digest\":" + digest +
           ",\"download_count\":4,\"created_at\":\"2026-12-13T07:19:38Z\","
           "\"browser_download_url\":\"https://github.com/o/r/releases/download/v0.5.2/" + name + "\"}";
}

static std::string Release(const std::string& assets)
{
    return "{\"url\":\"https://api.github.com/repos/o/r/releases/1\",\"html_url\":\"https://github.com/o/r/releases/tag/v0.5.2\","
           "\"tag_name\":\"v0.5.2\",\"assets\":[" + assets + "],\"tarball_url\":\"https://api.github.com/repos/o/r/tarball/v0.5.2\","
           "\"body\":\"Download the zip. \\\"digest\\\" and \\\"browser_download_url\\\" are only words here.\"}";
}

static const char kShaSetup[] = "5804ad9624a95415976d501a2fecda8ca39ec56d4c1b3d954c2362c97cfc1f53";
static const char kShaPackage[] = "dab4be958c7c7f373e825f9d50f4673adcee64d96c5fe0f2625a205a7bfc98ef";
static const char kShaSymbols[] = "c2589e0402b413ff5e6da2c5d935ebcfd8205e1eb9d074c6bfeeb355c305ca0c";

static std::string Quoted(const char* sha)
{
    return std::string("\"sha256:") + sha + "\"";
}

static void TestReleaseAssets()
{
    const std::string base = "https://github.com/o/r/releases/download/v0.5.2/";

    // The order GitHub returns for 0.5.2 (by name): installer, package, symbols.
    {
        auto a = PickReleaseAssets(Release(Asset("SplitDisplay-Setup-v0.5.2-x64.exe", Quoted(kShaSetup)) + "," +
                                           Asset("SplitDisplay-v0.5.2-x64.zip", Quoted(kShaPackage)) + "," +
                                           Asset("SplitDisplay-v0.5.2-x64_symbols.zip", Quoted(kShaSymbols))));
        CHECK(a.zipUrl == base + "SplitDisplay-v0.5.2-x64.zip");
        CHECK(a.zipSha256 == kShaPackage);
        CHECK(a.setupUrl == base + "SplitDisplay-Setup-v0.5.2-x64.exe");
    }
    // A symbols archive that sorts first (the 0.5.0 name) is skipped, and its checksum with it.
    {
        auto a = PickReleaseAssets(Release(Asset("SplitDisplay-v0.5.0-x64-symbols.zip", Quoted(kShaSymbols)) + "," +
                                           Asset("SplitDisplay-v0.5.0-x64.zip", Quoted(kShaPackage))));
        CHECK(a.zipUrl == base + "SplitDisplay-v0.5.0-x64.zip");
        CHECK(a.zipSha256 == kShaPackage);
        CHECK(a.setupUrl.empty());
    }
    // No checksum listed for the package: none is reported, and the one of the asset before it is
    // not taken for it.
    {
        auto a = PickReleaseAssets(Release(Asset("SplitDisplay-Setup-v0.5.2-x64.exe", Quoted(kShaSetup)) + "," +
                                           Asset("SplitDisplay-v0.5.2-x64.zip", "null")));
        CHECK(a.zipUrl == base + "SplitDisplay-v0.5.2-x64.zip");
        CHECK(a.zipSha256.empty());
    }
    // Only a well-formed SHA-256 counts; upper case is accepted and lowered.
    CHECK(Sha256FromDigest(std::string("sha256:") + kShaPackage) == kShaPackage);
    CHECK(Sha256FromDigest("sha256:DAB4BE958C7C7F373E825F9D50F4673ADCEE64D96C5FE0F2625A205A7BFC98EF") == kShaPackage);
    CHECK(Sha256FromDigest("sha512:" + std::string(64, 'a')).empty());
    CHECK(Sha256FromDigest("sha256:" + std::string(63, 'a')).empty());
    CHECK(Sha256FromDigest("sha256:" + std::string(63, 'a') + "g").empty());
    CHECK(PickReleaseAssets("{\"message\":\"Not Found\"}").zipUrl.empty());
}

static bool WriteBytes(const std::wstring& path, const std::string& bytes)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(f, bytes.data(), (DWORD)bytes.size(), &written, nullptr) && written == bytes.size();
    CloseHandle(f);
    return ok;
}

static bool Exists(const std::wstring& path)
{
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static void TestSha256(const std::wstring& dir)
{
    {
        Sha256 sha;
        CHECK(sha.Hex() == L"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    }
    {
        // Fed in pieces, as a download is.
        Sha256 sha;
        sha.Update("a", 1);
        sha.Update("bc", 2);
        CHECK(sha.Hex() == L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    }
    std::wstring file = dir + L"\\abc.bin";
    CHECK(WriteBytes(file, "abc"));
    CHECK(Sha256OfFile(file) == L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(Sha256OfFile(dir + L"\\missing.bin").empty());
}

static bool Run(std::wstring cmd, const std::wstring& cwd)
{
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, cwd.c_str(), &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

static void TestStagePackage(const std::wstring& dir)
{
    // A package with the one file the extraction looks for, zipped by the system's tar.
    std::wstring src = dir + L"\\src", zip = dir + L"\\package-download.zip";
    CreateDirectoryW(src.c_str(), nullptr);
    CHECK(WriteBytes(src + L"\\splitdisplay.exe", "not really a program"));
    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    CHECK(Run(L"\"" + std::wstring(sys) + L"\\tar.exe\" -a -cf \"" + zip + L"\" splitdisplay.exe", src));
    std::wstring sha = Sha256OfFile(zip);
    CHECK(sha.size() == 64);

    // The right checksum: unpacked, and the copy of the package is gone.
    std::wstring good = dir + L"\\good";
    CreateDirectoryW(good.c_str(), nullptr);
    CHECK(StagePackage(zip, sha, good) == kStageOk);
    CHECK(Sha256OfFile(good + L"\\splitdisplay.exe") == Sha256OfFile(src + L"\\splitdisplay.exe"));
    CHECK(!Exists(good + L"\\package.zip"));

    // A checksum for something else: refused, nothing unpacked, nothing left behind.
    std::wstring bad = dir + L"\\bad";
    CreateDirectoryW(bad.c_str(), nullptr);
    CHECK(StagePackage(zip, std::wstring(64, L'0'), bad) == kStageChecksumMismatch);
    CHECK(!Exists(bad + L"\\splitdisplay.exe"));
    CHECK(!Exists(bad + L"\\package.zip"));

    // The file changed after its checksum was taken (what a swap in TEMP would look like).
    std::string bytes(1, 'x');
    HANDLE f = CreateFileW(zip.c_str(), FILE_APPEND_DATA, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    DWORD written = 0;
    CHECK(f != INVALID_HANDLE_VALUE && WriteFile(f, bytes.data(), 1, &written, nullptr));
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    std::wstring swapped = dir + L"\\swapped";
    CreateDirectoryW(swapped.c_str(), nullptr);
    CHECK(StagePackage(zip, sha, swapped) == kStageChecksumMismatch);
    CHECK(!Exists(swapped + L"\\splitdisplay.exe"));

    CHECK(StagePackage(dir + L"\\missing.zip", sha, swapped) == kStageFailed);
}

int main()
{
    // Scratch files go next to the test binary: the build folder is writable wherever the tests run.
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    dir = dir.substr(0, dir.find_last_of(L'\\')) + L"\\update-test-" + std::to_wstring(GetCurrentProcessId());
    if (!CreateDirectoryW(dir.c_str(), nullptr))
    {
        std::printf("FAIL cannot create %ls (%lu)\n", dir.c_str(), GetLastError());
        return 1;
    }

    TestReleaseAssets();
    TestSha256(dir);
    TestStagePackage(dir);

    wchar_t sys[MAX_PATH] = {};
    GetSystemDirectoryW(sys, MAX_PATH);
    Run(L"\"" + std::wstring(sys) + L"\\cmd.exe\" /c rd /s /q \"" + dir + L"\"", sys);

    if (g_failures == 0) std::printf("update_test: all passed\n");
    return g_failures ? 1 : 0;
}
