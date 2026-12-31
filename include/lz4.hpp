#pragma once
// C++17/C++23 RAII wrapper for LZ4 1.11.1. The frame format (.lz4 files): one-shot compress/decompress
// and streaming Compressor/Decompressor. Raw blocks: compressBlock/decompressBlock. Errors carry the
// library's LZ4F_ERROR_* code as std::error_code (lz4::errc).

// The error codes (LZ4F_errorCodes), LZ4F_getErrorCode and LZ4F_getBlockSize are in the part of
// lz4frame.h for static linking only: they may change in a new lz4 release and a DLL does not export
// them. Safe here: CMake pins the release and links it statically.
#ifndef LZ4F_STATIC_LINKING_ONLY
#define LZ4F_STATIC_LINKING_ONLY
#endif
#include <lz4.h>
#include <lz4frame.h>

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace lz4 {

// errc, category(), Error and Bytes are shared by the C++17 and C++23 variants below: one category
// object, so error codes compare equal in a program that mixes both standards.

// The LZ4F_ERROR_* codes of lz4frame.h, spelled as there: e.code == lz4::errc::frameType_unknown.
enum class errc {
    generic = LZ4F_ERROR_GENERIC,
    maxBlockSize_invalid = LZ4F_ERROR_maxBlockSize_invalid,
    blockMode_invalid = LZ4F_ERROR_blockMode_invalid,
    parameter_invalid = LZ4F_ERROR_parameter_invalid,
    compressionLevel_invalid = LZ4F_ERROR_compressionLevel_invalid,
    headerVersion_wrong = LZ4F_ERROR_headerVersion_wrong,
    blockChecksum_invalid = LZ4F_ERROR_blockChecksum_invalid,
    reservedFlag_set = LZ4F_ERROR_reservedFlag_set,
    allocation_failed = LZ4F_ERROR_allocation_failed,
    srcSize_tooLarge = LZ4F_ERROR_srcSize_tooLarge,
    dstCapacity_tooSmall = LZ4F_ERROR_dstCapacity_tooSmall,
    frameHeader_incomplete = LZ4F_ERROR_frameHeader_incomplete,
    frameType_unknown = LZ4F_ERROR_frameType_unknown,
    frameSize_wrong = LZ4F_ERROR_frameSize_wrong,
    srcPtr_wrong = LZ4F_ERROR_srcPtr_wrong,
    decompressionFailed = LZ4F_ERROR_decompressionFailed,
    headerChecksum_invalid = LZ4F_ERROR_headerChecksum_invalid,
    contentChecksum_invalid = LZ4F_ERROR_contentChecksum_invalid,
    frameDecoding_alreadyStarted = LZ4F_ERROR_frameDecoding_alreadyStarted,
    compressionState_uninitialized = LZ4F_ERROR_compressionState_uninitialized,
    parameter_null = LZ4F_ERROR_parameter_null,
    io_write = LZ4F_ERROR_io_write,
    io_read = LZ4F_ERROR_io_read,
};

} // namespace lz4

template <>
struct std::is_error_code_enum<lz4::errc> : std::true_type {};

namespace lz4 {

// name() "lz4"; message() is LZ4F_getErrorName()'s text, e.g. "ERROR_frameType_unknown".
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "lz4"; }
        std::string message(int c) const override
        {
            return LZ4F_getErrorName(std::size_t{0} - static_cast<std::size_t>(c)); // C returns -code as size_t
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == lz4::errc::decompressionFailed
    std::string message;  // code.message(), or a clearer text for the errors the wrapper itself finds
};

using Bytes = std::vector<std::uint8_t>;

} // namespace lz4

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace lz4 { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace lz4 { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without the NUL at its end), a std::vector,
// std::array or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Classes only. Not a char*: in f(p, n) the size n would be taken for the next parameter. Say
    // std::string_view(p, n).
    template <class T, std::enable_if_t<std::is_class_v<T> && !std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view>, int> = 0>
    Input(const T& text)
        : Span(reinterpret_cast<const std::uint8_t*>(std::string_view(text).data()), std::string_view(text).size())
    {
    }

    // A literal or a constant array: all of it, but for one NUL at its end. A NUL inside is data.
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N))
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

    // {pointer, size} and {first, last}, as for a span.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(first, size)
    {
    }
    template <class It, class End,
              std::enable_if_t<!std::is_integral_v<End> && std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first, last)
    {
    }
};

// Decompressed bytes as text, without a copy: std::string s(asText(bytes)). Valid as long as the bytes.
inline std::string_view asText(span<const std::uint8_t> bytes) noexcept
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

namespace detail {

inline unexpected<Error> fail(LZ4F_errorCodes e, const char* message = nullptr)
{
    const std::error_code code(static_cast<int>(e), category());
    return unexpected<Error>(Error{code, message ? std::string(message) : code.message()});
}

// C does not check its context for NULL (it would crash), so the wrapper does.
inline unexpected<Error> dead()
{
    return fail(LZ4F_ERROR_parameter_null, "no lz4 context: the object was moved from or an earlier call failed");
}

struct Free {
    void operator()(LZ4F_cctx* c) const noexcept { LZ4F_freeCompressionContext(c); }
    void operator()(LZ4F_dctx* d) const noexcept { LZ4F_freeDecompressionContext(d); }
};

inline LZ4F_preferences_t prefs(int level, bool contentChecksum)
{
    LZ4F_preferences_t p{}; // zeroed: C's defaults (64 KB linked blocks, no checksums, one thread)
    p.compressionLevel = level;
    p.frameInfo.contentChecksumFlag = contentChecksum ? LZ4F_contentChecksumEnabled : LZ4F_noContentChecksum;
    return p;
}

} // namespace detail

// ---- Frames: the .lz4 format, self-contained and readable by the lz4 tool ------------------------
// level: 0 fast (the default), 2..12 smaller but slower, below 0 faster but bigger. Any int is valid:
// C treats levels over 12 as 12. contentChecksum: adds a checksum of the data, verified by decompress.

// Compresses all of src into one frame (LZ4F_compressFrame).
// Errors: allocation_failed. Like any std::vector, the output can throw std::bad_alloc.
inline Result<Bytes> compress(Input src, int level = 0, bool contentChecksum = false)
{
    const LZ4F_preferences_t prefs = detail::prefs(level, contentChecksum);
    Bytes out(LZ4F_compressFrameBound(src.size(), &prefs)); // always enough (lz4frame.h)
    const std::size_t n = LZ4F_compressFrame(out.data(), out.size(), src.data(), src.size(), &prefs);
    if (LZ4F_isError(n))
        return detail::fail(LZ4F_getErrorCode(n));
    out.resize(n);
    out.shrink_to_fit(); // the buffer was sized for the worst case; the output is usually far smaller
    return out;
}

// Streaming compressor. Owns an LZ4F_cctx (LZ4F_freeCompressionContext on destruction); move-only.
// Every call appends to `out`; clear it once you have used the bytes. `in` must not be a view of
// `out`: growing out moves its bytes. After an error `out` is as before the call. After any error or
// exception, and when moved from, the object is dead: every later call gives parameter_null.
class Compressor {
public:
    // Errors: allocation_failed.
    static Result<Compressor> create(int level = 0, bool contentChecksum = false)
    {
        LZ4F_cctx* c = nullptr;
        if (const std::size_t r = LZ4F_createCompressionContext(&c, LZ4F_VERSION); LZ4F_isError(r))
            return detail::fail(LZ4F_getErrorCode(r));
        return Compressor(c, detail::prefs(level, contentChecksum));
    }

    // Compresses `in`. lz4 holds back the last, not yet full block (up to 64 KB) until finish() or flush().
    Result<void> write(Input in, Bytes& out)
    {
        // C writes only when a block fills up; before that no room is needed, so a small write does
        // not pay for zeroing 64 KB of it.
        const std::size_t block = LZ4F_getBlockSize(LZ4F_default), held = held_ + in.size();
        auto r = append(out, held < block ? 0 : LZ4F_compressBound(in.size(), &prefs_),
                        [in](LZ4F_cctx* c, void* dst, std::size_t room) {
                            // never NULL: C passes even an empty input to memcpy
                            const void* src = in.empty() ? static_cast<const void*>("") : in.data();
                            return LZ4F_compressUpdate(c, dst, room, src, in.size(), nullptr);
                        });
        if (r)
            held_ = held % block;
        return r;
    }

    // Sends out everything written so far, so the other side can decode it now (LZ4F_flush). The frame
    // goes on; each flush ends a block early and costs some compression.
    Result<void> flush(Bytes& out)
    {
        auto r = append(out, LZ4F_compressBound(0, &prefs_), [](LZ4F_cctx* c, void* dst, std::size_t room) {
            return LZ4F_flush(c, dst, room, nullptr);
        });
        if (r)
            held_ = 0;
        return r;
    }

    // Sends out everything and ends the frame. The next call starts a new frame.
    Result<void> finish(Bytes& out)
    {
        auto r = append(out, LZ4F_compressBound(0, &prefs_), [](LZ4F_cctx* c, void* dst, std::size_t room) {
            return LZ4F_compressEnd(c, dst, room, nullptr);
        });
        if (r) {
            held_ = 0;
            begun_ = false;
        }
        return r;
    }

private:
    Compressor(LZ4F_cctx* c, const LZ4F_preferences_t& prefs) noexcept : ctx_(c), prefs_(prefs) {}

    // Appends what call(ctx, dst, room) writes, after the frame header if the frame is new.
    // room: LZ4F_compressBound(), with which C always succeeds and flush/end need only one call.
    template <class Fn>
    Result<void> append(Bytes& out, std::size_t room, Fn call)
    {
        auto ctx = std::move(ctx_); // put back only on success
        if (!ctx)
            return detail::dead();
        const std::size_t start = out.size();
        out.resize(start + LZ4F_HEADER_SIZE_MAX + room);
        std::size_t used = start, n = 0;
        if (!begun_) {
            n = LZ4F_compressBegin(ctx.get(), out.data() + used, out.size() - used, &prefs_);
            used += n;
        }
        if (!LZ4F_isError(n)) {
            n = call(ctx.get(), out.data() + used, out.size() - used);
            used += n;
        }
        if (LZ4F_isError(n)) {
            out.resize(start);
            return detail::fail(LZ4F_getErrorCode(n));
        }
        out.resize(used);
        begun_ = true;
        ctx_ = std::move(ctx);
        return {};
    }

    std::unique_ptr<LZ4F_cctx, detail::Free> ctx_;
    LZ4F_preferences_t prefs_;
    std::size_t held_ = 0; // bytes C holds back, always less than a block
    bool begun_ = false;   // the frame header is written
};

// Streaming decompressor. Owns an LZ4F_dctx (LZ4F_freeDecompressionContext on destruction); move-only.
class Decompressor {
public:
    // Errors: allocation_failed.
    static Result<Decompressor> create()
    {
        LZ4F_dctx* d = nullptr;
        if (const std::size_t r = LZ4F_createDecompressionContext(&d, LZ4F_VERSION); LZ4F_isError(r))
            return detail::fail(LZ4F_getErrorCode(r));
        return Decompressor(d);
    }

    // Decompresses all of `in`, appending to `out`; `in` must not be a view of `out`. Frames may follow
    // one another, as for `lz4 -d`; skippable frames are skipped. Returns true when the data so far
    // ends exactly at the end of a frame, false when the frame needs more (at the end of a file: cut off).
    // maxOut caps out.size(): more is dstCapacity_tooSmall. The size a frame declares is not used to
    // allocate, C only checks it (frameSize_wrong). C's own buffers take up to 8.2 MB on top.
    // Errors: frameType_unknown (not a frame, also after the last one; C can tell only from 7 bytes, fewer count
    // as the start of a frame), decompressionFailed, contentChecksum_invalid and the other header and checksum
    // codes, allocation_failed.
    // After an error `out` is as before the call; after an exception (std::bad_alloc) it may hold part of
    // the output. After either, and when moved from, the object is dead: every later call gives parameter_null.
    Result<bool> write(Input in, Bytes& out, std::size_t maxOut = SIZE_MAX)
    {
        if (ctx_ && in.empty())
            return done_;
        auto ctx = std::move(ctx_); // put back only on success
        if (!ctx)
            return detail::dead();
        const std::size_t start = out.size();
        const std::size_t limit = maxOut == SIZE_MAX ? SIZE_MAX : maxOut + 1; // one byte over: "too big"
        // `out` grows only when full: resizing it for every frame would zero it again each time, which
        // is quadratic for many small frames.
        std::size_t used = start, chunk = std::max<std::size_t>(in.size(), 256);
        for (;;) {
            if (used == out.size()) {
                // used can already be over the limit: then no room
                out.resize(used + std::min<std::size_t>(chunk, limit - std::min<std::size_t>(used, limit)));
                chunk *= 2;
            }
            std::size_t read = in.size(), written = out.size() - used;
            const std::size_t hint = LZ4F_decompress(ctx.get(), out.data() + used, &written, in.data(), &read, nullptr);
            in = in.subspan(read);
            used += written;
            if (LZ4F_isError(hint) || used > maxOut) {
                out.resize(start);
                return detail::fail(LZ4F_isError(hint) ? LZ4F_getErrorCode(hint) : LZ4F_ERROR_dstCapacity_tooSmall);
            }
            // hint 0: a frame has ended. Otherwise C stops only for lack of input or room.
            if (in.empty() && (hint == 0 || used < out.size())) {
                out.resize(used);
                ctx_ = std::move(ctx);
                return done_ = hint == 0;
            }
        }
    }

private:
    explicit Decompressor(LZ4F_dctx* d) noexcept : ctx_(d) {}
    std::unique_ptr<LZ4F_dctx, detail::Free> ctx_;
    bool done_ = false; // the input so far ends at the end of a frame
};

// Decompresses every frame in src, one after another, as `lz4 -d` does.
// maxSize caps the output: more is dstCapacity_tooSmall (vector growth: up to about 3 x maxSize of
// memory at the peak). An src that ends inside a frame, or is empty, is io_read, the code lz4file.c
// uses for a file cut short; so are 1..6 bytes of anything else. Other errors: see Decompressor::write.
inline Result<Bytes> decompress(Input src, std::size_t maxSize)
{
    auto d = Decompressor::create();
    if (!d)
        return unexpected<Error>(d.error());
    Bytes out;
    const auto done = d->write(src, out, maxSize);
    if (!done)
        return unexpected<Error>(done.error());
    if (!*done)
        return detail::fail(LZ4F_ERROR_io_read, "the input is empty or ends inside an lz4 frame");
    return out;
}

// ---- Raw blocks: no header, no sizes, no checksum ------------------------------------------------
// For formats that store the sizes themselves. A block is not a frame: decompress() and the lz4 tool
// cannot read it, and decompressBlock() rejects every frame.
// The block API of C has no error codes, only 0 or a negative number; here they become lz4::errc.

// Compresses src into one raw block (LZ4_compress_default).
// Errors: srcSize_tooLarge (over LZ4_MAX_INPUT_SIZE = 2 113 929 216 bytes).
inline Result<Bytes> compressBlock(Input src)
{
    if (src.size() > LZ4_MAX_INPUT_SIZE)
        return detail::fail(LZ4F_ERROR_srcSize_tooLarge);
    const int size = static_cast<int>(src.size());
    Bytes out(static_cast<std::size_t>(LZ4_compressBound(size))); // always enough (lz4.h)
    const int n = LZ4_compress_default(reinterpret_cast<const char*>(src.data()), reinterpret_cast<char*>(out.data()),
                                       size, static_cast<int>(out.size()));
    if (n <= 0)
        return detail::fail(LZ4F_ERROR_GENERIC); // cannot happen with that much room
    out.resize(static_cast<std::size_t>(n));
    out.shrink_to_fit(); // the buffer was sized for the worst case; the output is usually far smaller
    return out;
}

// Decompresses one raw block (LZ4_decompress_safe). `block` must be exactly the block; maxSize is the
// most bytes it may decompress to. That much is allocated up front, so pass the real size if you know it.
// Errors: dstCapacity_tooSmall (C's -2: more than maxSize bytes, or corrupt), decompressionFailed (every
// other negative result: corrupt, cut short, or made with a dictionary), srcSize_tooLarge (over INT_MAX bytes).
inline Result<Bytes> decompressBlock(Input block, std::size_t maxSize)
{
    if (block.size() > INT_MAX)
        return detail::fail(LZ4F_ERROR_srcSize_tooLarge);
    // One byte of a block adds at most 255 bytes of output: a small block never needs all of a huge maxSize.
    const std::size_t room = std::min<std::size_t>(block.size() < maxSize / 255 ? block.size() * 255 : maxSize, INT_MAX);
    Bytes out(std::max<std::size_t>(room, 1)); // C computes pointers from it, so never NULL
    const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(block.data()), reinterpret_cast<char*>(out.data()),
                                      static_cast<int>(block.size()), static_cast<int>(room));
    if (n < 0)
        return detail::fail(n == -2 ? LZ4F_ERROR_dstCapacity_tooSmall : LZ4F_ERROR_decompressionFailed);
    out.resize(static_cast<std::size_t>(n));
    out.shrink_to_fit(); // the buffer had room for maxSize; the output may be far smaller
    return out;
}

}} // namespace lz4::cxx23 or lz4::cxx17
