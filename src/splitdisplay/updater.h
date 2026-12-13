// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once

#include <Windows.h>

#include <functional>
#include <string>

struct UpdateInfo
{
    bool ok = false;              // GitHub API call succeeded
    bool hasUpdate = false;       // remote version > running version
    bool isMajorOrMinor = false;  // remote major/minor > running major/minor
    int major = 0, minor = 0, patch = 0;
    std::wstring tag;             // e.g. L"v0.5.0"
    std::wstring version;         // e.g. L"0.5.0"
    std::wstring zipUrl;          // direct asset URL for SplitDisplay-v*-x64.zip
    std::wstring zipSha256;       // its SHA-256 as GitHub lists it (64 hex digits), or empty
    std::wstring setupUrl;        // direct asset URL for SplitDisplay-Setup-v*-x64.exe (if present)
    std::wstring htmlUrl;         // release web page
    std::wstring error;           // non-empty when !ok
};

// Queries https://api.github.com/repos/Haku0002/SplitDisplay/releases/latest via WinHTTP.
UpdateInfo CheckForGitHubUpdate();

// True if SplitDisplay is installed under %ProgramFiles%SplitDisplay at >= the running binary's
// version AND the matching protocol driver is currently loaded.
bool IsInstalledAndCurrent();

// True if local driver + tool files are available next to this binary (release folder, installed
// folder, or a developer build tree).
bool CanInstallFromLocal();

// Installs or repairs from the files next to this binary: asks for elevation once, and the
// elevated "stage-install" command (below) does the rest. Once the install script starts it stops
// the current SplitDisplay, signs & installs the driver, updates %ProgramFiles%\SplitDisplay, and
// reopens the new settings window.
bool RunLocalInstall(const std::function<void(const std::wstring&)>& onStatus, std::wstring& errOut);

// Downloads the release package from GitHub with live progress, checks it against the SHA-256
// GitHub lists for it, and hands it to the elevated "stage-install" command to upgrade in place.
bool RunGitHubUpgrade(const UpdateInfo& info, const std::function<void(const std::wstring&)>& onStatus, std::wstring& errOut);

// Exit codes of "splitdisplay stage-install".
enum StageResult : int
{
    kStageOk = 0,
    kStageFailed = 1,
    kStageChecksumMismatch = 2,
    kStageExtractFailed = 3,
};

// "splitdisplay stage-install --local | --zip FILE --sha256 HEX" (internal, elevated): puts the
// files to install into a folder under %ProgramFiles%\SplitDisplay\staging, which only
// administrators can write to, and starts install.ps1 from there. A package is first copied
// there and must then match the checksum, so it cannot be changed after it was checked.
int RunStagedInstall(int argc, wchar_t** argv);

// The package half of the above, on a folder that already exists: copy, verify, extract.
// Returns a StageResult; on a mismatch nothing is extracted.
int StagePackage(const std::wstring& zipPath, const std::wstring& sha256Hex, const std::wstring& stageDir);
