#include "StreamOutput.h"
#include <algorithm>
#include <cerrno>
#include <limits>

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__) && __has_include(<stdio_ext.h>)
#include <stdio_ext.h>
#endif
#endif

namespace ii::io {
namespace {
// The C stream functions use errno on Windows as well. Keep the native error
// available even when the high-level result is just a disconnected receiver.
Result<void> output_error(int number) {
    auto code=ErrorCode::system_error;
    if (number==EBADF || number==EPIPE) code=ErrorCode::closed;
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    else if (number==ECONNRESET || number==ENOTCONN || number==ESHUTDOWN) code=ErrorCode::closed;
#endif
    else if (number==EAGAIN) code=ErrorCode::would_block;
    return std::unexpected(Error{code,{number ? number : EIO,std::generic_category()}});
}

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
// Never queue a failed frame in stdio for fclose or process shutdown to retry.
// A closed Darwin socket may already reject changes to its descriptor flags.
int write_frame(int descriptor, std::string_view bytes, [[maybe_unused]] bool socket=false) {
    constexpr auto limit=static_cast<std::size_t>(std::numeric_limits<ssize_t>::max());
    while (!bytes.empty()) {
        const auto length=std::min(bytes.size(),limit);
#if defined(MSG_NOSIGNAL)
        const auto written=socket ? ::send(descriptor,bytes.data(),length,MSG_NOSIGNAL)
                                  : ::write(descriptor,bytes.data(),length);
#else
        const auto written=::write(descriptor,bytes.data(),length);
#endif
        if (written<0 && errno==EINTR) continue;
        if (written<=0) return written<0 && errno ? errno : EIO;
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
    return 0;
}

// A borrowed endpoint cannot retain channel-style permanent protection. Avoid
// modifying the process handler, including while another thread is receiving I/O.
template<class Write>
int protected_output([[maybe_unused]] int descriptor, Write write, [[maybe_unused]] bool framework=false) noexcept {
#if defined(__APPLE__) && defined(F_GETNOSIGPIPE) && defined(F_SETNOSIGPIPE)
    // Darwin may send the signal to another worker. Only the borrowed endpoint
    // may be changed, and the owner's original setting must survive even EPIPE.
    const int previous=::fcntl(descriptor,F_GETNOSIGPIPE);
    if (previous<0 || (!previous && ::fcntl(descriptor,F_SETNOSIGPIPE,1)<0)) return errno;
    const int result=write();
    if (!previous && ::fcntl(descriptor,F_SETNOSIGPIPE,0)<0 && !result) return errno;
    return result;
#elif defined(__APPLE__)
    return ENOTSUP;
#else
    sigset_t blocked{},previous{},pending{};
    sigemptyset(&blocked);
    sigaddset(&blocked,SIGPIPE);
    if (const int error=::pthread_sigmask(SIG_BLOCK,&blocked,&previous)) return error;
    int result=0;
    if (::sigpending(&pending)!=0) result=errno;
    else {
        const bool hadSignal=sigismember(&pending,SIGPIPE)==1;
        result=write();
        // An ignored disposition queues nothing. A signal that predated this
        // write belongs to the caller, even if SIGPIPE was already blocked.
        // A framework may discard errno on its way back to us. Never release
        // a SIGPIPE generated in this isolated write into the event loop.
        if ((framework || result==EPIPE) && !hadSignal && ::sigpending(&pending)==0 && sigismember(&pending,SIGPIPE)==1) {
            int received=0;
            while (::sigwait(&blocked,&received)==EINTR) {}
            if (!result) result=EPIPE;
        }
    }
    const int restored=::pthread_sigmask(SIG_SETMASK,&previous,nullptr);
    return result ? result : restored;
#endif
}
#endif
}

// FILE ownership remains with the host. Only pipes and sockets need the POSIX
// write barrier. Keep normal stream semantics for files, terminals and Windows.
Result<void> write_stream(std::FILE* destination, std::string_view bytes) {
    if (!destination) return std::unexpected(Error{ErrorCode::invalid_argument,{}});
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    const int descriptor=::fileno(destination);
    if (descriptor<0) return output_error(errno);
    struct stat info{};
    if (::fstat(descriptor,&info)!=0) return output_error(errno);
    if (S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode)) {
        ::flockfile(destination);
        // Native socket sends can stay per-call, including Darwin sockets
        // that already refuse changes to the descriptor after disconnect.
        const int result=
#if defined(MSG_NOSIGNAL)
            S_ISSOCK(info.st_mode) ? write_frame(descriptor,bytes,true) :
#endif
            protected_output(descriptor,[&]() noexcept { return write_frame(descriptor,bytes); });
        ::funlockfile(destination);
        if (result) return output_error(result);
        return {};
    }
#endif
    if (!bytes.empty() && std::fwrite(bytes.data(),1,bytes.size(),destination)!=bytes.size())
        return output_error(errno);
    if (std::fflush(destination)!=0) return output_error(errno);
    return {};
}

// Preserve the framework's existing destination, formatting and custom
// handlers. A callback failure cannot skip the guarded flush or restoration.
Result<void> guard_stream_output(std::FILE* destination, const std::function<void()> &writer) noexcept {
    if (!destination || !writer) return std::unexpected(Error{ErrorCode::invalid_argument,{}});
    const auto deliver=[&](bool endpoint) noexcept {
        int failure=0;
        errno=0;
        try { writer(); }
        catch (...) { failure=EIO; }
        const int reported=errno;
        if (std::fflush(destination)!=0) {
            if (!failure) failure=errno ? errno : EIO;
            // Darwin can retain a failed stdio write for fclose to replay
            // after restoring the descriptor flags. Discard only this failed
            // endpoint frame. The caller flushed earlier output at handoff.
            if (endpoint) {
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
                (void)::fpurge(destination);
#elif defined(__linux__) && __has_include(<stdio_ext.h>)
                ::__fpurge(destination);
#endif
            }
        }
        if (!failure && (std::ferror(destination) || reported==EPIPE))
            failure=reported ? reported : EIO;
        return failure;
    };
    int failure=0;
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    const int descriptor=::fileno(destination);
    if (descriptor<0) return output_error(errno);
    struct stat info{};
    if (::fstat(descriptor,&info)!=0) return output_error(errno);
    if (S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode)) {
        ::flockfile(destination);
        failure=protected_output(descriptor,[&]() noexcept { return deliver(true); },true);
        ::funlockfile(destination);
    } else
#endif
        failure=deliver(false);
    if (failure) return output_error(failure);
    return {};
}
} // namespace ii::io
