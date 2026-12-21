#include "startup_trace.hpp"
#include "desktop_stdio.hpp"
#include "application.hpp"
#include "crash_log.hpp"

#include <exception>
#include <iostream>

#ifdef NANE_GAME_HOST_DLL
extern "C" __declspec(dllexport) int nane_run_game(const int argc, char** argv) {
#else
int main(const int argc, char** argv) {
    nane::initialize_desktop_stdio();
#endif
    nane::trace_startup("entry");
    nane::install_crash_handlers("nane", argc, argv);
    try {
        nane::Application application;
        return application.run(argc, argv);
    } catch (const std::exception& error) {
        const auto log_path = nane::write_crash_log("Fatal Exception", error.what());
        std::cerr << "fatal exception: " << error.what() << '\n';
        if (!log_path.empty()) {
            std::cerr << "crash log written to: " << log_path.string() << '\n';
        }
        return 1;
    } catch (...) {
        const auto log_path = nane::write_crash_log(
            "Unknown Fatal Exception",
            "Non-std::exception thrown");
        std::cerr << "fatal exception: unknown non-std::exception\n";
        if (!log_path.empty()) {
            std::cerr << "crash log written to: " << log_path.string() << '\n';
        }
        return 1;
    }
}
