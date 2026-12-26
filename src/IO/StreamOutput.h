#pragma once
#include "Channel.h"
#include <cstdio>
#include <functional>
#include <string_view>

namespace ii::io {
// Synchronously deliver bytes to a borrowed, byte-oriented output stream.
// The caller owns the stream, flushes other writers before handoff, keeps it
// open and serializes all aliases through return. Socket and pipe bytes go
// directly to the kernel. File and console buffers are flushed before return.
// A disconnected peer returns closed without changing process signal disposition.
// An error may follow a partial write. Never replay a frame solely on this result.
[[nodiscard]] Result<void> write_stream(std::FILE* destination, std::string_view bytes);

// Protect a synchronous framework writer that formats directly to the given
// stream, for example a diagnostic routed through an installed message handler.
// The owner flushes earlier data and grants exclusive use of the live stream
// and all aliases until return. Failed endpoint bytes may be discarded. The
// writer may not redirect or close it, queue deferred writes,
// or wait on another writer. It is called at most once, only after protection
// succeeds. The result covers thrown exceptions and detectable output errors.
// Prefer write_stream for bytes controlled by the caller.
[[nodiscard]] Result<void> guard_stream_output(std::FILE* destination, const std::function<void()> &writer) noexcept;
} // namespace ii::io
