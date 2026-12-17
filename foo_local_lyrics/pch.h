#pragma once

#define _WIN32_WINNT _WIN32_WINNT_WIN10
#define NOMINMAX

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// pfc.h 會 include winsock2.h，要放在 windows.h 前面（同 foo_ui_columns 的 pch.h）
#include "../pfc/pfc.h"

#include <Windows.h>

#include "../foobar2000/SDK/foobar2000.h"
