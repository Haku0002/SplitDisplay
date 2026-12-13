// SPDX-License-Identifier: GPL-3.0-only
// Copyright (C) 2026 Haku0002

#pragma once
#include <string>

// Minimal logger: console + append to a file next to the executable.
void LogInit(const wchar_t* fileName);
void Log(const wchar_t* fmt, ...);
