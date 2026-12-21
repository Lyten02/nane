#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdio>
#include <io.h>
#endif

namespace nane {
inline void initialize_desktop_stdio() noexcept {
#ifdef _WIN32
    // A GUI subsystem image has no default console. Preserve explicit handles
    // from the launcher, MCP clients and shell redirection, including stdin.
    const bool need_out = _fileno(stdout) < 0;
    const bool need_err = _fileno(stderr) < 0;
    const bool need_in = _fileno(stdin) < 0;
    if ((need_out || need_err || need_in) && AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* stream = nullptr;
        if (need_out) freopen_s(&stream, "CONOUT$", "w", stdout);
        if (need_err) freopen_s(&stream, "CONOUT$", "w", stderr);
        if (need_in) freopen_s(&stream, "CONIN$", "r", stdin);
    }
    if (GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_PIPE)
        std::setvbuf(stdout, nullptr, _IONBF, 0);
#endif
}
} // namespace nane
