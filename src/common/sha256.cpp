// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#include "sha256.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <vector>

Sha256::Sha256()
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) return;
    m_Alg = alg;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) return;
    m_Hash = hash;
    m_Ok = true;
}

Sha256::~Sha256()
{
    if (m_Hash) BCryptDestroyHash(m_Hash);
    if (m_Alg) BCryptCloseAlgorithmProvider(m_Alg, 0);
}

void Sha256::Update(const void* data, size_t size)
{
    auto* p = (PUCHAR)data;
    while (m_Ok && size)
    {
        ULONG n = (ULONG)std::min<size_t>(size, 1u << 30);
        m_Ok = BCRYPT_SUCCESS(BCryptHashData(m_Hash, p, n, 0));
        p += n;
        size -= n;
    }
}

std::wstring Sha256::Hex()
{
    UCHAR digest[32];
    if (!m_Ok || !BCRYPT_SUCCESS(BCryptFinishHash(m_Hash, digest, sizeof(digest), 0))) return L"";
    m_Ok = false;
    std::wstring hex;
    for (UCHAR b : digest)
    {
        hex += L"0123456789abcdef"[b >> 4];
        hex += L"0123456789abcdef"[b & 15];
    }
    return hex;
}

std::wstring Sha256OfFile(const std::wstring& path)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return L"";
    Sha256 sha;
    std::vector<BYTE> buf(64 * 1024);
    bool ok = true;
    for (;;)
    {
        DWORD read = 0;
        ok = ReadFile(f, buf.data(), (DWORD)buf.size(), &read, nullptr) != FALSE;
        if (!ok || read == 0) break;
        sha.Update(buf.data(), read);
    }
    CloseHandle(f);
    return ok ? sha.Hex() : L"";
}
