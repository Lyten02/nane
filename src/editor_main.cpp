#include "startup_trace.hpp"
#include "desktop_stdio.hpp"
#include "editor_application.hpp"

#include <exception>
#include <iostream>

int main(const int argc, char** argv) {
    nane::initialize_desktop_stdio();
    nane::trace_startup("entry");
    try {
        nane::EditorApplication application;
        return application.run(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << "fatal exception: " << error.what() << '\n';
        return 1;
    }
}
