#pragma once
#include "../../src/common.h"

bool RequestHostElevation(HWND owner);
bool FinishHostElevation(DWORD parentId, uint64_t created);
bool RelaunchStandardHost();
