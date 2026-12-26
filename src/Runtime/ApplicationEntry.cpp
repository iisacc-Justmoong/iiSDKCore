#include <iiSDKCore/Runtime/Application.h>
#include <iiSDKCore/IO/StreamOutput.h>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include "ApplicationEntryArguments.h"
#endif

namespace {
// Console delivery is optional. A closed error pipe must leave the original
// startup result intact and must not force retries of an application hook.
void diagnostic(std::string_view message) {
    (void)ii::io::write_stream(stderr,message);
}
int failure(const ii::core::Error& error) {
    diagnostic(error.message);
    if (error.cause) {
        try { std::rethrow_exception(error.cause); }
        catch (const std::exception& cause) { diagnostic(": "); diagnostic(cause.what()); }
        catch (...) { diagnostic(": native callback exception"); }
    }
    diagnostic("\n");
    return 1;
}
}
int main(int argc, char** argv) {
    try {
#if defined(_WIN32)
        (void)argc; (void)argv;
        int count = 0;
        auto* raw = ::CommandLineToArgvW(::GetCommandLineW(), &count);
        if (!raw) return failure({ii::core::ErrorCode::failed, "Cannot parse the Windows command line"});
        struct LocalArguments final {
            wchar_t** value;
            ~LocalArguments() { ::LocalFree(value); }
        } release{raw};
        if (count < 0) return failure({ii::core::ErrorCode::failed, "Invalid Windows argument count"});
        auto decoded = ii::runtime::detail::decode_windows_arguments(
            std::span<wchar_t* const>(raw, static_cast<std::size_t>(count)));
        if (!decoded) return failure(decoded.error());
        auto arguments = std::move(*decoded);
#else
        std::vector<std::string> arguments;
        for (int i = 0; i < argc; ++i) arguments.emplace_back(argv[i]);
#endif
        ii::runtime::Application application(std::move(arguments));
        auto configured = ii::runtime::configure_application(application);
        if (!configured) return failure(configured.error());
        auto result = application.exec();
        if (!result) return failure(result.error());
        return *result;
    } catch (const std::exception& error) {
        diagnostic("Application startup failed: "); diagnostic(error.what()); diagnostic("\n"); return 1;
    } catch (...) { diagnostic("Application startup failed\n"); return 1; }
}
