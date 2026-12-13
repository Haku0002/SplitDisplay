// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once
// Picks the installable files out of a GitHub "release" API response. Plain string code without
// any Windows dependency, so it is unit tested (tests/update_test.cpp).

#include <cstddef>
#include <string>

// Minimal JSON string-field extractor for GitHub Releases API responses: the value of the first
// "key" at or after startPos, or "" if there is none.
inline std::string ExtractJsonString(const std::string& json, const char* key, size_t startPos = 0, size_t* nextPos = nullptr)
{
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle, startPos);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return "";
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return "";
    std::string out;
    for (size_t i = pos + 1; i < json.size(); i++)
    {
        char c = json[i];
        if (c == '\\' && i + 1 < json.size())
        {
            out += json[++i];
            continue;
        }
        if (c == '"')
        {
            if (nextPos) *nextPos = i + 1;
            return out;
        }
        out += c;
    }
    return "";
}

// "sha256:<64 hex digits>" -> the digits in lowercase; "" for anything else.
inline std::string Sha256FromDigest(const std::string& digest)
{
    const std::string prefix = "sha256:";
    if (digest.size() != prefix.size() + 64 || digest.compare(0, prefix.size(), prefix) != 0) return "";
    std::string hex;
    for (size_t i = prefix.size(); i < digest.size(); i++)
    {
        char c = digest[i];
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return "";
        hex += c;
    }
    return hex;
}

struct ReleaseAssets
{
    std::string zipUrl;    // the release package
    std::string zipSha256; // its SHA-256 (64 lowercase hex digits) when GitHub lists one
    std::string setupUrl;  // the single-file installer
};

inline ReleaseAssets PickReleaseAssets(const std::string& json)
{
    ReleaseAssets out;
    const std::string urlKey = "\"browser_download_url\"";
    auto endsWith = [](const std::string& s, const char* tail) {
        std::string t = tail;
        return s.size() > t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0;
    };
    size_t pos = 0;
    while (pos < json.size())
    {
        size_t at = json.find(urlKey, pos);
        if (at == std::string::npos) break;
        size_t next = 0;
        std::string url = ExtractJsonString(json, "browser_download_url", at, &next);
        if (url.empty() || next <= at) break;
        // GitHub lists an asset's "digest" inside the same object, ahead of its download URL.
        std::string sha;
        size_t digestAt = json.rfind("\"digest\"", at);
        if (digestAt != std::string::npos && digestAt >= pos) sha = Sha256FromDigest(ExtractJsonString(json, "digest", digestAt));
        pos = next;

        std::string lower = url;
        for (auto& ch : lower)
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
        // A release also carries a symbols zip (PDBs for reading crash dumps): never install that one.
        bool symbols = lower.find("symbols") != std::string::npos;
        if (endsWith(lower, ".zip") && !symbols && out.zipUrl.empty())
        {
            out.zipUrl = url;
            out.zipSha256 = sha;
        }
        else if (endsWith(lower, ".exe") && out.setupUrl.empty())
        {
            out.setupUrl = url;
        }
    }
    return out;
}
