// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once
// SHA-256 through Windows CNG, as 64 lowercase hex digits. Used to check a release package
// before it is installed.

#include <string>

class Sha256
{
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void Update(const void* data, size_t size);
    std::wstring Hex(); // finishes the hash (call once); empty if it could not be computed

private:
    void* m_Alg = nullptr;  // BCRYPT_ALG_HANDLE
    void* m_Hash = nullptr; // BCRYPT_HASH_HANDLE
    bool m_Ok = false;
};

// Empty if the file cannot be read.
std::wstring Sha256OfFile(const std::wstring& path);
