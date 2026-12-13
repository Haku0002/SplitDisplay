// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#include "updater.h"

#include <Windows.h>
#include <Shellapi.h>
#include <winhttp.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <tuple>
#include <vector>

#include "embedded_scripts.h" // generated from release/ by CMakeLists.txt
#include "log.h"
#include "release_assets.h"
#include "sha256.h"
#include "shm.h"

#ifndef SD_VER_MAJOR
#define SD_VER_MAJOR 0
#define SD_VER_MINOR 4
#define SD_VER_PATCH 0
#endif

namespace
{

struct HttpHandle
{
    HINTERNET h = nullptr;
    HttpHandle() = default;
    explicit HttpHandle(HINTERNET v) : h(v) {}
    ~HttpHandle() { if (h) WinHttpCloseHandle(h); }
    operator HINTERNET() const { return h; }
};

std::wstring Utf8ToWide(const std::string& s)
{
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

std::wstring SelfPath()
{
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return p;
}

std::wstring DirOf(const std::wstring& path)
{
    auto pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : path.substr(0, pos);
}

bool FileExists(const std::wstring& path)
{
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::tuple<int, int, int> ParseSemVer(const std::wstring& s)
{
    int maj = 0, min = 0, pat = 0;
    const wchar_t* p = s.c_str();
    while (*p && (*p < L'0' || *p > L'9')) p++;
    swscanf_s(p, L"%d.%d.%d", &maj, &min, &pat);
    return { maj, min, pat };
}

std::tuple<int, int, int> FileVersionOf(const std::wstring& path)
{
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!sz) return { 0, 0, 0 };
    std::vector<BYTE> buf(sz);
    if (!GetFileVersionInfoW(path.c_str(), 0, sz, buf.data())) return { 0, 0, 0 };
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", (LPVOID*)&ffi, &len) || !ffi) return { 0, 0, 0 };
    return { (int)HIWORD(ffi->dwFileVersionMS), (int)LOWORD(ffi->dwFileVersionMS), (int)HIWORD(ffi->dwFileVersionLS) };
}

// The installer runs elevated and starts other programs. They are named by full path: one found
// through the search path (the folder of this exe, the current folder) is not to be trusted there.
std::wstring SystemDir()
{
    wchar_t p[MAX_PATH] = {};
    GetSystemDirectoryW(p, MAX_PATH);
    return p;
}

std::wstring PowerShellExe()
{
    return SystemDir() + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
}

std::wstring ProgramDir()
{
    wchar_t pf[MAX_PATH] = {};
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\SplitDisplay", pf, MAX_PATH);
    return pf;
}

// Runs a command line without a window and waits for it; true if it exited with 0 in time.
bool RunHidden(std::wstring cmd, DWORD timeoutMs)
{
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

// Deletes a folder and everything in it. Links to other folders are removed, never followed.
void RemoveTree(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring path = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path.c_str(), fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(path.c_str());
            else if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(path.c_str());
            else RemoveTree(path);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

bool WriteUtf8File(const std::wstring& path, const char* text)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD len = (DWORD)strlen(text), written = 0;
    bool ok = WriteFile(f, text, len, &written, nullptr) && written == len;
    CloseHandle(f);
    return ok;
}

// The embedded scripts carry LF line ends (CMake strips CR); cmd.exe misparses LF-only batch
// files in places, so scripts are written back with CRLF.
bool WriteScriptFile(const std::wstring& path, const char* text)
{
    std::string crlf;
    for (const char* p = text; *p; p++)
    {
        if (*p == '\n') crlf += '\r';
        crlf += *p;
    }
    return WriteUtf8File(path, crlf.c_str());
}

std::string ReadUtf8File(const std::wstring& path)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return "";
    DWORD sz = GetFileSize(f, nullptr), read = 0;
    std::string out(sz, '\0');
    if (sz && !ReadFile(f, out.data(), sz, &read, nullptr)) out.clear();
    CloseHandle(f);
    return out;
}

// Stamps DriverVer into a staged SplitDisplayIdd.inf using the same scheme as
// scripts/make-release.ps1 (1.<major*100+minor>.<patch>.<n>), with <n> = local HHMM, so a local
// build ranks above the release of the same version and above earlier builds of the same day.
void StampInfDriverVer(const std::wstring& infPath)
{
    std::string content = ReadUtf8File(infPath);
    if (content.empty()) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char verLine[128];
    sprintf_s(verLine, "DriverVer = %02u/%02u/%04u,1.%d.%d.%u", st.wMonth, st.wDay, st.wYear, SD_VER_MAJOR * 100 + SD_VER_MINOR, SD_VER_PATCH,
        st.wHour * 100u + st.wMinute);
    size_t pos = content.find("DriverVer");
    if (pos == std::string::npos) return;
    size_t eol = content.find_first_of("\r\n", pos);
    content.replace(pos, eol == std::string::npos ? std::string::npos : eol - pos, verLine);
    WriteUtf8File(infPath, content.c_str());
}


struct LocalSourcePaths
{
    std::wstring splitdisplayExe;
    std::wstring sdctlExe;
    std::wstring driverDll;
    std::wstring driverInf;
    std::wstring installPs1;
    std::wstring uninstallPs1;
};

bool FindLocalPayload(LocalSourcePaths& out)
{
    std::wstring self = SelfPath();
    std::wstring here = DirOf(self);
    std::wstring prog = L"C:\\Program Files\\SplitDisplay";
    wchar_t pf[MAX_PATH] = {};
    if (ExpandEnvironmentStringsW(L"%ProgramFiles%\\SplitDisplay", pf, MAX_PATH) && pf[0]) prog = pf;

    out.splitdisplayExe = self;
    for (const auto& cand : { here + L"\\sdctl.exe", prog + L"\\sdctl.exe" })
        if (out.sdctlExe.empty() && FileExists(cand)) out.sdctlExe = cand;

    for (const auto& cand : {
             here + L"\\driver\\SplitDisplayIdd.dll",
             here + L"\\SplitDisplayIdd.dll",
             prog + L"\\driver\\SplitDisplayIdd.dll" })
        if (out.driverDll.empty() && FileExists(cand)) out.driverDll = cand;

    for (const auto& cand : {
             here + L"\\driver\\SplitDisplayIdd.inf",
             here + L"\\..\\..\\driver\\SplitDisplayIdd.inf",
             here + L"\\..\\driver\\SplitDisplayIdd.inf",
             prog + L"\\driver\\SplitDisplayIdd.inf" })
        if (out.driverInf.empty() && FileExists(cand)) out.driverInf = cand;

    for (const auto& cand : {
             here + L"\\install.ps1",
             here + L"\\..\\..\\release\\install.ps1",
             prog + L"\\install.ps1" })
        if (out.installPs1.empty() && FileExists(cand)) out.installPs1 = cand;

    for (const auto& cand : {
             here + L"\\uninstall.ps1",
             here + L"\\..\\..\\release\\uninstall.ps1",
             prog + L"\\uninstall.ps1" })
        if (out.uninstallPs1.empty() && FileExists(cand)) out.uninstallPs1 = cand;

    return !out.splitdisplayExe.empty() && !out.sdctlExe.empty() && !out.driverDll.empty() && !out.driverInf.empty();
}

// sha256Out receives the SHA-256 of the bytes as they came off the network (not of the file, which
// sits in a folder other programs can write to).
bool DownloadUrlToFile(const std::wstring& url, const std::wstring& destPath,
    const std::function<void(uint64_t, uint64_t)>& onProgress, std::wstring& sha256Out, std::wstring& errOut)
{
    URL_COMPONENTS uc{ sizeof(uc) };
    wchar_t host[256] = {}, path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = ARRAYSIZE(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = ARRAYSIZE(path);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc))
    {
        errOut = L"Invalid download URL.";
        return false;
    }

    HttpHandle session(WinHttpOpen(L"SplitDisplay/" SPLITDISPLAY_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) { errOut = L"WinHttpOpen failed."; return false; }
    WinHttpSetTimeouts(session, 8000, 10000, 15000, 30000);

    HttpHandle conn(WinHttpConnect(session, host, uc.nPort, 0));
    if (!conn) { errOut = L"Could not connect to GitHub."; return false; }

    DWORD flags = uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    HttpHandle req(WinHttpOpenRequest(conn, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!req) { errOut = L"Could not create download request."; return false; }

    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr))
    {
        errOut = L"Network error while downloading release.";
        return false;
    }

    DWORD status = 0, statusSz = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSz, WINHTTP_NO_HEADER_INDEX);
    if (status != 200)
    {
        errOut = L"Download returned HTTP " + std::to_wstring(status) + L".";
        return false;
    }

    wchar_t clBuf[64] = {};
    DWORD clSz = sizeof(clBuf);
    uint64_t totalBytes = 0;
    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, clBuf, &clSz, WINHTTP_NO_HEADER_INDEX))
        totalBytes = _wcstoui64(clBuf, nullptr, 10);

    HANDLE f = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
    {
        errOut = L"Could not create temporary download file.";
        return false;
    }

    std::vector<BYTE> buf(64 * 1024);
    uint64_t downloaded = 0;
    Sha256 sha;
    for (;;)
    {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) { CloseHandle(f); errOut = L"Download interrupted."; return false; }
        if (avail == 0) break;
        while (avail > 0)
        {
            DWORD chunk = avail > (DWORD)buf.size() ? (DWORD)buf.size() : avail;
            DWORD read = 0;
            if (!WinHttpReadData(req, buf.data(), chunk, &read) || read == 0)
            {
                CloseHandle(f);
                errOut = L"Download read error.";
                return false;
            }
            DWORD written = 0;
            if (!WriteFile(f, buf.data(), read, &written, nullptr) || written != read)
            {
                CloseHandle(f);
                errOut = L"Disk write error during download.";
                return false;
            }
            sha.Update(buf.data(), read);
            downloaded += read;
            avail -= read;
            if (onProgress) onProgress(downloaded, totalBytes);
        }
    }
    CloseHandle(f);
    sha256Out = sha.Hex();
    return true;
}

bool ExtractZipToDir(const std::wstring& zipPath, const std::wstring& destDir, std::wstring& errOut)
{
    CreateDirectoryW(destDir.c_str(), nullptr);
    // Prefer built-in tar.exe (fast, native on Windows 10/11); fall back to PowerShell Expand-Archive.
    if (RunHidden(L"\"" + SystemDir() + L"\\tar.exe\" -xf \"" + zipPath + L"\" -C \"" + destDir + L"\"", 60000) &&
        FileExists(destDir + L"\\splitdisplay.exe"))
        return true;
    if (RunHidden(L"\"" + PowerShellExe() + L"\" -NoProfile -ExecutionPolicy Bypass -Command \"Expand-Archive -LiteralPath '" + zipPath +
                      L"' -DestinationPath '" + destDir + L"' -Force\"", 120000) &&
        FileExists(destDir + L"\\splitdisplay.exe"))
        return true;
    errOut = L"Could not extract the release archive.";
    return false;
}

// Copies this build's files into the staging folder (install or repair from what is on disk).
int StageLocal(const std::wstring& stageDir)
{
    LocalSourcePaths src;
    if (!FindLocalPayload(src))
    {
        Log(L"stage-install: driver files not found next to splitdisplay.exe");
        return kStageFailed;
    }
    std::wstring drvDir = stageDir + L"\\driver";
    CreateDirectoryW(drvDir.c_str(), nullptr);
    bool ok = CopyFileW(src.splitdisplayExe.c_str(), (stageDir + L"\\splitdisplay.exe").c_str(), FALSE) &&
              CopyFileW(src.sdctlExe.c_str(), (stageDir + L"\\sdctl.exe").c_str(), FALSE) &&
              CopyFileW(src.driverDll.c_str(), (drvDir + L"\\SplitDisplayIdd.dll").c_str(), FALSE) &&
              CopyFileW(src.driverInf.c_str(), (drvDir + L"\\SplitDisplayIdd.inf").c_str(), FALSE);
    if (!ok)
    {
        Log(L"stage-install: could not copy the program files (%lu)", GetLastError());
        return kStageFailed;
    }
    StampInfDriverVer(drvDir + L"\\SplitDisplayIdd.inf");

    // Always use the latest embedded install/uninstall scripts so upgrades handle running processes cleanly.
    WriteScriptFile(stageDir + L"\\install.ps1", kEmbeddedInstallPs1);
    WriteScriptFile(stageDir + L"\\uninstall.ps1", kEmbeddedUninstallPs1);
    WriteScriptFile(stageDir + L"\\Install.cmd", kEmbeddedInstallCmd);
    WriteScriptFile(stageDir + L"\\Uninstall.cmd", kEmbeddedUninstallCmd);
    return kStageOk;
}

// Starts install.ps1 from the staging folder in a console window of its own and returns: the
// script stops every running splitdisplay.exe, this one included, before it replaces the files.
bool StartInstallScript(const std::wstring& stageDir)
{
    // A package brings its own scripts (always as new as its binaries); the embedded copies only
    // fill in what is missing.
    std::wstring script = stageDir + L"\\install.ps1";
    if (!FileExists(script)) WriteScriptFile(script, kEmbeddedInstallPs1);
    if (!FileExists(stageDir + L"\\uninstall.ps1")) WriteScriptFile(stageDir + L"\\uninstall.ps1", kEmbeddedUninstallPs1);
    if (!FileExists(stageDir + L"\\Install.cmd")) WriteScriptFile(stageDir + L"\\Install.cmd", kEmbeddedInstallCmd);
    if (!FileExists(stageDir + L"\\Uninstall.cmd")) WriteScriptFile(stageDir + L"\\Uninstall.cmd", kEmbeddedUninstallCmd);

    // The settings window closes once this starts, so a failure must stay on screen. Only scripts
    // that declare the switch get it: an older package's script would reject an unknown parameter.
    std::wstring cmd = L"\"" + PowerShellExe() + L"\" -NoProfile -ExecutionPolicy Bypass -File \"" + script + L"\"";
    if (ReadUtf8File(script).find("PauseOnError") != std::string::npos) cmd += L" -PauseOnError";
    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW; // this process was started hidden; the script's console is not
    si.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    // Started in the system folder, so nothing keeps the staging folder busy: the script deletes it.
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, SystemDir().c_str(), &si, &pi))
    {
        Log(L"stage-install: could not start PowerShell (%lu)", GetLastError());
        return false;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// Runs "splitdisplay stage-install <args>" elevated (one UAC prompt) and waits for it to hand over
// to the install script.
bool LaunchStager(const std::wstring& args, std::wstring& errOut)
{
    std::wstring self = SelfPath();
    std::wstring params = L"stage-install " + args;
    SHELLEXECUTEINFOW sei{ sizeof(sei) };
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = self.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei))
    {
        DWORD err = GetLastError();
        errOut = err == ERROR_CANCELLED ? L"Administrator permission was declined." : (L"Could not start installer (error " + std::to_wstring(err) + L").");
        return false;
    }
    DWORD code = kStageFailed;
    if (sei.hProcess)
    {
        WaitForSingleObject(sei.hProcess, 5 * 60 * 1000);
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
    }
    if (code == kStageOk) return true;
    errOut = code == kStageChecksumMismatch ? L"The downloaded package does not match its checksum. Nothing was installed."
           : code == kStageExtractFailed    ? L"Could not extract the release archive."
                                            : L"Could not prepare the installer. See splitdisplay.log (Debug tab, Open folder).";
    return false;
}

} // namespace

int StagePackage(const std::wstring& zipPath, const std::wstring& sha256Hex, const std::wstring& stageDir)
{
    // Checked on a copy inside the staging folder: the downloaded file itself sits where any
    // program of the user could still swap it after a check.
    std::wstring copy = stageDir + L"\\package.zip";
    if (!CopyFileW(zipPath.c_str(), copy.c_str(), TRUE))
    {
        Log(L"stage-install: could not copy %s (%lu)", zipPath.c_str(), GetLastError());
        return kStageFailed;
    }
    std::wstring actual = Sha256OfFile(copy);
    if (actual.empty() || _wcsicmp(actual.c_str(), sha256Hex.c_str()) != 0)
    {
        Log(L"stage-install: checksum mismatch, expected %s, the package has %s", sha256Hex.c_str(), actual.c_str());
        DeleteFileW(copy.c_str());
        return kStageChecksumMismatch;
    }
    std::wstring err;
    bool ok = ExtractZipToDir(copy, stageDir, err);
    DeleteFileW(copy.c_str());
    if (!ok)
    {
        Log(L"stage-install: %s", err.c_str());
        return kStageExtractFailed;
    }
    return kStageOk;
}

int RunStagedInstall(int argc, wchar_t** argv)
{
    std::wstring zip, sha;
    bool local = false;
    for (int i = 2; i < argc; i++)
    {
        std::wstring a = argv[i];
        if (a == L"--local") local = true;
        else if (a == L"--zip" && i + 1 < argc) zip = argv[++i];
        else if (a == L"--sha256" && i + 1 < argc) sha = argv[++i];
    }
    if (local != zip.empty() || (!local && sha.size() != 64))
    {
        Log(L"usage: splitdisplay stage-install --local | --zip FILE --sha256 HEX");
        return kStageFailed;
    }

    // Everything that is about to run elevated or be installed is put together under Program
    // Files, where only administrators can write (a new folder there inherits that). The user's
    // TEMP is writable by every program of the user: a file staged there could be swapped between
    // the moment it is checked and the moment it is used.
    std::wstring program = ProgramDir(), root = program + L"\\staging";
    RemoveTree(root); // left behind by an install that was interrupted
    std::wstring stage = root + L"\\" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    CreateDirectoryW(program.c_str(), nullptr);
    CreateDirectoryW(root.c_str(), nullptr);
    int result = kStageFailed;
    if (CreateDirectoryW(stage.c_str(), nullptr))
    {
        result = local ? StageLocal(stage) : StagePackage(zip, sha, stage);
        if (result == kStageOk && !StartInstallScript(stage)) result = kStageFailed;
    }
    else
    {
        Log(L"stage-install: could not create %s (%lu)", stage.c_str(), GetLastError());
    }
    if (result != kStageOk)
    {
        RemoveTree(stage);
        RemoveDirectoryW(root.c_str());    // only if empty
        RemoveDirectoryW(program.c_str()); // only if empty: nothing was installed before
    }
    return result;
}

UpdateInfo CheckForGitHubUpdate()
{
    UpdateInfo info;
    HttpHandle session(WinHttpOpen(L"SplitDisplay/" SPLITDISPLAY_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) { info.error = L"WinHttpOpen failed"; return info; }
    WinHttpSetTimeouts(session, 5000, 8000, 8000, 12000);

    HttpHandle conn(WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!conn) { info.error = L"Could not connect to api.github.com"; return info; }

    HttpHandle req(WinHttpOpenRequest(conn, L"GET", L"/repos/Haku0002/SplitDisplay/releases/latest", nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!req) { info.error = L"WinHttpOpenRequest failed"; return info; }

    const wchar_t* hdrs = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpSendRequest(req, hdrs, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req, nullptr))
    {
        info.error = L"Could not reach GitHub Releases";
        return info;
    }

    DWORD status = 0, sz = sizeof(status);
    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
    if (status != 200)
    {
        info.error = L"GitHub API HTTP " + std::to_wstring(status);
        return info;
    }

    std::string body;
    for (;;)
    {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
        size_t old = body.size();
        body.resize(old + avail);
        DWORD read = 0;
        if (!WinHttpReadData(req, body.data() + old, avail, &read)) break;
        body.resize(old + read);
        if (body.size() > 2 * 1024 * 1024) break;
    }

    std::string tag = ExtractJsonString(body, "tag_name");
    if (tag.empty())
    {
        info.error = L"No release tag found";
        return info;
    }
    info.tag = Utf8ToWide(tag);
    info.htmlUrl = Utf8ToWide(ExtractJsonString(body, "html_url"));
    auto [maj, min, pat] = ParseSemVer(info.tag);
    info.major = maj;
    info.minor = min;
    info.patch = pat;
    wchar_t vbuf[64];
    swprintf_s(vbuf, L"%d.%d.%d", maj, min, pat);
    info.version = vbuf;

    ReleaseAssets assets = PickReleaseAssets(body);
    info.zipUrl = Utf8ToWide(assets.zipUrl);
    info.zipSha256 = Utf8ToWide(assets.zipSha256);
    info.setupUrl = Utf8ToWide(assets.setupUrl);

    std::tuple<int, int, int> localVer{ SD_VER_MAJOR, SD_VER_MINOR, SD_VER_PATCH };
    std::tuple<int, int, int> remoteVer{ maj, min, pat };
    info.ok = true;
    info.hasUpdate = remoteVer > localVer;
    info.isMajorOrMinor = maj > SD_VER_MAJOR || (maj == SD_VER_MAJOR && min > SD_VER_MINOR);
    return info;
}

bool IsInstalledAndCurrent()
{
    SharedView shm;
    if (!shm.OpenReadOnly() && !shm.Open()) return false;
    wchar_t pf[MAX_PATH] = {};
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\SplitDisplay\\splitdisplay.exe", pf, MAX_PATH);
    if (!FileExists(pf)) return false;
    auto instVer = FileVersionOf(pf);
    std::tuple<int, int, int> selfVer{ SD_VER_MAJOR, SD_VER_MINOR, SD_VER_PATCH };
    return instVer >= selfVer;
}

bool CanInstallFromLocal()
{
    LocalSourcePaths src;
    return FindLocalPayload(src);
}

bool RunLocalInstall(const std::function<void(const std::wstring&)>& onStatus, std::wstring& errOut)
{
    LocalSourcePaths src;
    if (!FindLocalPayload(src))
    {
        if (onStatus) onStatus(L"Local driver files not found; checking GitHub Releases...");
        UpdateInfo rel = CheckForGitHubUpdate();
        if (!rel.ok || rel.zipUrl.empty())
        {
            errOut = L"Driver files were not found next to splitdisplay.exe and GitHub Releases could not be reached.";
            return false;
        }
        return RunGitHubUpgrade(rel, onStatus, errOut);
    }

    if (onStatus) onStatus(L"Starting administrator installer...");
    return LaunchStager(L"--local", errOut);
}

bool RunGitHubUpgrade(const UpdateInfo& info, const std::function<void(const std::wstring&)>& onStatus, std::wstring& errOut)
{
    if (info.zipUrl.empty())
    {
        errOut = L"Release " + info.tag + L" does not contain a zip package.";
        return false;
    }
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring workDir = std::wstring(tmp) + L"SplitDisplay-Update-" + info.version + L"-" + std::to_wstring(GetTickCount64());
    CreateDirectoryW(workDir.c_str(), nullptr);
    std::wstring zipPath = workDir + L"\\release.zip";
    // The download is only handed over; whatever the outcome it is not needed afterwards.
    struct Cleanup
    {
        const std::wstring &file, &dir;
        ~Cleanup()
        {
            DeleteFileW(file.c_str());
            RemoveDirectoryW(dir.c_str());
        }
    } cleanup{ zipPath, workDir };

    if (onStatus) onStatus(L"Downloading SplitDisplay " + info.tag + L"...");
    std::wstring sha;
    bool dlOk = DownloadUrlToFile(info.zipUrl, zipPath, [&](uint64_t done, uint64_t total) {
        if (!onStatus) return;
        wchar_t msg[128];
        if (total > 0)
            swprintf_s(msg, L"Downloading %s... %llu / %llu KB (%llu%%)", info.tag.c_str(), done / 1024, total / 1024, done * 100 / total);
        else
            swprintf_s(msg, L"Downloading %s... %llu KB", info.tag.c_str(), done / 1024);
        onStatus(msg);
    }, sha, errOut);
    if (!dlOk) return false;
    if (sha.size() != 64)
    {
        errOut = L"Could not compute the checksum of the download.";
        return false;
    }
    // GitHub publishes the SHA-256 of every release file. A release without one (it has listed
    // them since 2025) is still installed: the checksum of what was received is carried through
    // to the elevated installer either way, so the file cannot be swapped on the way there.
    if (!info.zipSha256.empty() && _wcsicmp(info.zipSha256.c_str(), sha.c_str()) != 0)
    {
        Log(L"update: checksum mismatch, GitHub lists %s, the download has %s", info.zipSha256.c_str(), sha.c_str());
        errOut = L"The download does not match the checksum GitHub lists for " + info.tag + L". Nothing was installed.";
        return false;
    }

    if (onStatus) onStatus(L"Starting administrator upgrade to " + info.tag + L"...");
    return LaunchStager(L"--zip \"" + zipPath + L"\" --sha256 " + sha, errOut);
}
