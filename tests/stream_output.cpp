#include <iiSDKCore/IO/StreamOutput.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
// The only reader leaves before delivery. The test process uses the default disposition
// so an unprotected write cannot pass just because a test runner ignored SIGPIPE.
bool disconnected(int descriptor, int reader, bool alreadyProtected) {
    std::FILE* destination=::fdopen(descriptor,"w");
    if (!destination) { ::close(descriptor); return false; }
#if defined(__APPLE__) && defined(F_GETNOSIGPIPE) && defined(F_SETNOSIGPIPE)
    if (::fcntl(descriptor,F_SETNOSIGPIPE,int(alreadyProtected))<0) { std::fclose(destination); return false; }
#else
    (void)alreadyProtected;
#endif
    // Darwin refuses to set socket options once the peer has gone. Establish
    // the caller's state first, then disconnect before entering the API.
    if (::close(reader)!=0) { std::fclose(destination); return false; }
    sigset_t before{},after{};
    if (::pthread_sigmask(SIG_BLOCK,nullptr,&before)) { std::fclose(destination); return false; }
    const auto result=ii::io::write_stream(destination,"lost");
    // A framework controls the final write and may flush only on return.
    // Both a stdio failure and a swallowed low-level EPIPE must be contained.
    const auto formatted=ii::io::guard_stream_output(destination, [destination] {
        (void)std::fputs("diagnostic", destination);
    });
    std::clearerr(destination); // Verify the descriptor write independently.
    const auto raw=ii::io::guard_stream_output(destination, [descriptor] {
        (void)::write(descriptor, "lost", 4);
    });
    struct sigaction action{};
    bool restored=!::pthread_sigmask(SIG_BLOCK,nullptr,&after)
        && sigismember(&before,SIGPIPE)==sigismember(&after,SIGPIPE)
        && ::sigaction(SIGPIPE,nullptr,&action)==0 && action.sa_handler==SIG_DFL;
#if defined(__APPLE__) && defined(F_GETNOSIGPIPE) && defined(F_SETNOSIGPIPE)
    restored=restored && ::fcntl(descriptor,F_GETNOSIGPIPE)==int(alreadyProtected);
#endif
    // No failed frame may remain buffered for fclose to emit without protection.
    return std::fclose(destination)==0 && restored && !result && result.error().code==ii::io::ErrorCode::closed
        && !formatted && !raw;
}
}
#endif

// No application, GUI or user file is involved. A healthy sink must still receive
// binary data after a disconnected reader and a rejected null stream.
int main() {
    if (ii::io::write_stream(nullptr,"invalid")) return 1;
    bool called=false;
    if (ii::io::guard_stream_output(nullptr,[&] { called=true; }) || called) return 12;
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    if (::signal(SIGPIPE,SIG_DFL)==SIG_ERR) return 2;
    for (bool protectedInitially : {false,true}) {
        int endpoints[2]{};
        if (::pipe(endpoints)!=0 || !disconnected(endpoints[1],endpoints[0],protectedInitially)) return 3;
        if (::socketpair(AF_UNIX,SOCK_STREAM,0,endpoints)!=0 ||
            !disconnected(endpoints[1],endpoints[0],protectedInitially)) return 4;
    }
    // A subsequent response on a different pipe must be immediately readable
    // before fclose and must be emitted once, including embedded zero bytes.
    int pair[2]{};
    if (::pipe(pair)!=0) return 8;
    auto* writer=::fdopen(pair[1],"w");
    if (!writer || !ii::io::write_stream(writer,std::string_view("a\0b",3))) return 9;
    std::array<char,4> received{};
    if (::read(pair[0],received.data(),received.size())!=3 ||
        std::string_view(received.data(),3)!=std::string_view("a\0b",3)) return 10;
    if (ii::io::guard_stream_output(writer, [] { throw 7; })) return 13;
    if (!ii::io::guard_stream_output(writer, [writer] { (void)std::fputs("done", writer); })) return 14;
    if (::read(pair[0],received.data(),received.size())!=4 ||
        std::string_view(received.data(),4)!="done") return 15;
    if (std::fclose(writer)!=0 || ::read(pair[0],received.data(),1)!=0 || ::close(pair[0])!=0) return 11;
#endif
    // Use an exclusive, generated test output in CTest's working directory.
    const auto name="iisdk-stream-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    auto* file=std::fopen(name.c_str(),"w+bx");
    if (!file) return 5;
    constexpr std::string_view frame("a\0b",3);
    const bool delivered=ii::io::write_stream(file,frame) && ii::io::write_stream(file,"");
    std::rewind(file);
    std::array<char,4> buffer{};
    const bool matches=std::fread(buffer.data(),1,buffer.size(),file)==frame.size()
        && std::string_view(buffer.data(),frame.size())==frame;
    const bool closed=std::fclose(file)==0;
    return std::remove(name.c_str())==0 && delivered && closed && matches ? 0 : 7;
}
