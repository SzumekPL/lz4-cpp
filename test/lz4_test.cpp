#undef NDEBUG // keep asserts in Release builds
#include <lz4.hpp>

#include <algorithm>
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h> // after <windows.h>
#else
#include <sys/mman.h>
#include <sys/resource.h>
#endif

// The wrapper must behave exactly like the C API, above all on bad input. lz4 does not use errno, so
// the LZ4F_ERROR_* code (blocks: 0 or a negative number) and the bytes written are all there is to
// compare: every error must carry the C code in lz4::category(), with that code's message.
// Deliberate differences (fixes):
//  1. decompress() reads every frame, as `lz4 -d` does; LZ4F_decompress stops after each one. It is
//     compared with cDecompressAll, a raw C loop over the frames.
//  2. Input that ends inside a frame (or is empty) is io_read in decompress(), the code lz4file.c uses;
//     LZ4F_decompress only returns a hint above 0. Output over the limit is dstCapacity_tooSmall;
//     LZ4F_decompress just stops.
//  3. A moved-from object, and any object after an error or exception, gives parameter_null. C crashes on a NULL
//     context (the test never does that), and a failed LZ4F_dctx says decompressionState_needsReset.
//  4. Block errors become lz4::errc: -2 is dstCapacity_tooSmall, any other negative number is
//     decompressionFailed (blockError below).
//  5. Blocks over LZ4_MAX_INPUT_SIZE (compress) or INT_MAX (decompress) bytes are srcSize_tooLarge.
//     In C such a length does not fit the int parameter and wraps.

namespace {

using Bytes = std::vector<std::uint8_t>;
using In = lz4::span<const std::uint8_t>;

int compared = 0, errors = 0;
constexpr std::size_t kBlock = 64 * 1024; // lz4's default block size
const int kLevels[] = {INT_MIN, -65537, -1, 0, 1, 2, 3, 9, 10, 12, 13, INT_MAX};

const char* chars(const std::uint8_t* p) { return reinterpret_cast<const char*>(p); }
char* chars(std::uint8_t* p) { return reinterpret_cast<char*>(p); }

Bytes bytes(std::string_view s) { return Bytes(s.begin(), s.end()); }

Bytes cat(std::initializer_list<Bytes> parts)
{
    Bytes all;
    for (const Bytes& p : parts)
        all.insert(all.end(), p.begin(), p.end());
    return all;
}

Bytes head(const Bytes& b, std::size_t n) { return Bytes(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(n)); }

Bytes le32(std::uint32_t v)
{
    return {static_cast<std::uint8_t>(v), static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v >> 16),
            static_cast<std::uint8_t>(v >> 24)};
}

Bytes pseudoRandom(std::size_t n, std::uint32_t seed)
{
    Bytes v(n);
    for (auto& b : v) {
        seed = seed * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(seed >> 24);
    }
    return v;
}

// Compressible, but not trivially: random words from a small alphabet.
Bytes textLike(std::size_t n, std::uint32_t seed)
{
    Bytes v = pseudoRandom(n, seed);
    for (std::size_t i = 0; i < n; ++i)
        v[i] = i % 7 < 4 && i >= 1000 ? v[i - 1000 + v[i] % 3] : static_cast<std::uint8_t>('a' + v[i] % 16);
    return v;
}

// The wrapper's error is exactly the C code, in the lz4 category. message: C's text unless given.
bool is(const lz4::Error& e, LZ4F_ErrorEnum raw, std::string_view message = {})
{
    return e.code == std::error_code(raw, lz4::category()) &&
           e.message == (message.empty() ? e.code.message() : std::string(message)) &&
           e.code.message() == LZ4F_getErrorName(static_cast<std::size_t>(-static_cast<std::ptrdiff_t>(raw)));
}
constexpr std::string_view kCut = "the input is empty or ends inside an lz4 frame";
constexpr std::string_view kDead = "no lz4 context: the object was moved from or an earlier call failed";
bool isDead(const lz4::Error& e) { return is(e, LZ4F_ERROR_parameter_null, kDead); }

LZ4F_preferences_t prefs(int level, bool contentChecksum)
{
    LZ4F_preferences_t p = LZ4F_INIT_PREFERENCES;
    p.compressionLevel = level;
    p.frameInfo.contentChecksumFlag = contentChecksum ? LZ4F_contentChecksumEnabled : LZ4F_noContentChecksum;
    return p;
}

// One frame from raw C, with any preferences.
Bytes frame(const Bytes& src, const LZ4F_preferences_t& p)
{
    Bytes out(LZ4F_compressFrameBound(src.size(), &p));
    const std::size_t n = LZ4F_compressFrame(out.data(), out.size(), src.data(), src.size(), &p);
    assert(!LZ4F_isError(n));
    return head(out, n);
}

// The same from the streaming functions, in one piece. Not the bytes of frame(): LZ4F_compressFrame marks
// the blocks of a short input as independent.
Bytes streamFrame(const Bytes& src, const LZ4F_preferences_t& p)
{
    LZ4F_cctx* c = nullptr;
    assert(!LZ4F_isError(LZ4F_createCompressionContext(&c, LZ4F_VERSION)));
    Bytes out(LZ4F_HEADER_SIZE_MAX + 2 * LZ4F_compressBound(src.size(), &p));
    std::size_t n = LZ4F_compressBegin(c, out.data(), out.size(), &p);
    n += LZ4F_compressUpdate(c, out.data() + n, out.size() - n, src.empty() ? "" : chars(src.data()), src.size(), nullptr);
    n += LZ4F_compressEnd(c, out.data() + n, out.size() - n, nullptr);
    assert(n <= out.size()); // an error code would be huge
    LZ4F_freeCompressionContext(c);
    return head(out, n);
}

void sameCompress(const Bytes& src, int level, bool contentChecksum)
{
    ++compared;
    const auto ours = lz4::compress(src, level, contentChecksum);
    assert(ours && *ours == frame(src, prefs(level, contentChecksum)));
}

// What `lz4 -d` does, in raw C: frame after frame, with all the input and maxSize + 1 bytes of room.
// LZ4F_OK_NoError (out holds the result), C's error, dstCapacity_tooSmall, or io_read if cut off.
LZ4F_ErrorEnum cDecompressAll(const Bytes& src, std::size_t maxSize, Bytes& out)
{
    LZ4F_dctx* d = nullptr;
    assert(!LZ4F_isError(LZ4F_createDecompressionContext(&d, LZ4F_VERSION)));
    out.assign(maxSize + 1, 0xEE);
    std::size_t in = 0, used = 0;
    LZ4F_ErrorEnum result = LZ4F_OK_NoError;
    do {
        std::size_t read = src.size() - in, written = out.size() - used;
        const std::size_t r = LZ4F_decompress(d, out.data() + used, &written, src.data() + in, &read, nullptr);
        in += read;
        used += written;
        result = LZ4F_isError(r)  ? LZ4F_getErrorCode(r)
                 : used > maxSize ? LZ4F_ERROR_dstCapacity_tooSmall
                 : r != 0         ? LZ4F_ERROR_io_read // room left, so the input ran out
                                  : LZ4F_OK_NoError;
    } while (result == LZ4F_OK_NoError && in < src.size());
    LZ4F_freeDecompressionContext(d);
    out.resize(used);
    return result;
}

void sameDecompress(const Bytes& src, std::size_t maxSize)
{
    ++compared;
    Bytes want;
    const LZ4F_ErrorEnum raw = cDecompressAll(src, maxSize, want);
    const auto ours = lz4::decompress(src, maxSize);
    if (raw != LZ4F_OK_NoError) {
        ++errors;
        assert(!ours && is(ours.error(), raw, raw == LZ4F_ERROR_io_read ? kCut : std::string_view{}));
        return;
    }
    assert(ours && *ours == want);
}

// Streaming compression side by side: `src` in pieces of inStep bytes, a flush after every flushEvery-th
// one (0: never), then the end. The outputs must agree after every call. Returns the frame.
Bytes sameStreamCompress(LZ4F_cctx* raw, lz4::Compressor& ours, const Bytes& src, const LZ4F_preferences_t& p,
                         std::size_t inStep, int flushEvery)
{
    Bytes a, b{0xAA}; // the wrapper appends: what is already there must stay
    Bytes buf(LZ4F_HEADER_SIZE_MAX);
    auto took = [&](std::size_t r) {
        assert(!LZ4F_isError(r));
        a.insert(a.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(r));
    };
    auto same = [&](const lz4::Result<void>& r) {
        ++compared;
        assert(r && b.size() == a.size() + 1 && b[0] == 0xAA && std::equal(a.begin(), a.end(), b.begin() + 1));
    };
    took(LZ4F_compressBegin(raw, buf.data(), buf.size(), &p));
    buf.resize(LZ4F_compressBound(std::min(inStep, src.size()), &p));
    same(ours.write({}, b)); // an empty write only makes the header, here with a NULL data()
    int calls = 0;
    for (In rest(src); !rest.empty();) {
        const In piece = rest.first(std::min<std::size_t>(inStep, rest.size()));
        rest = rest.subspan(piece.size());
        took(LZ4F_compressUpdate(raw, buf.data(), buf.size(), piece.data(), piece.size(), nullptr));
        same(ours.write(piece, b));
        same(ours.write({}, b)); // changes nothing, also with bytes held back
        if (flushEvery && ++calls % flushEvery == 0) {
            took(LZ4F_flush(raw, buf.data(), buf.size(), nullptr));
            same(ours.flush(b));
            same(ours.flush(b)); // nothing left to flush
        }
    }
    took(LZ4F_compressEnd(raw, buf.data(), buf.size(), nullptr));
    same(ours.finish(b));
    return a;
}

// Streaming decompression side by side: `src` in pieces of inStep bytes. C gets kRoom bytes of room again
// and again until a piece is used up; the wrapper gets the piece once. Same bytes, same end-of-frame flag
// and same error after every piece. Returns the last C code, OK if there was no error.
LZ4F_ErrorEnum sameStreamDecompress(const Bytes& src, std::size_t inStep, Bytes& out)
{
    constexpr std::size_t kRoom = 5000;
    LZ4F_dctx* raw = nullptr;
    assert(!LZ4F_isError(LZ4F_createDecompressionContext(&raw, LZ4F_VERSION)));
    auto ours = lz4::Decompressor::create();
    assert(ours);
    Bytes a, buf(kRoom);
    bool done = false;
    LZ4F_ErrorEnum result = LZ4F_OK_NoError;
    for (In rest(src); !rest.empty() && result == LZ4F_OK_NoError;) {
        ++compared;
        const In piece = rest.first(std::min<std::size_t>(inStep, rest.size()));
        rest = rest.subspan(piece.size());
        const std::size_t before = a.size();
        for (In in = piece;;) {
            std::size_t read = in.size(), written = kRoom;
            const std::size_t r = LZ4F_decompress(raw, buf.data(), &written, in.data(), &read, nullptr);
            if (LZ4F_isError(r)) {
                result = LZ4F_getErrorCode(r);
                break;
            }
            in = in.subspan(read);
            a.insert(a.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(written));
            done = r == 0;
            if (in.empty() && (done || written < kRoom))
                break;
        }
        const auto o = ours->write(piece, out);
        if (result != LZ4F_OK_NoError) {
            ++errors;
            assert(!o && is(o.error(), result));
            assert(out.size() == before && std::equal(out.begin(), out.end(), a.begin())); // as before the call
            assert(isDead(ours->write(piece, out).error()) && isDead(ours->write({}, out).error())); // fix 3
            std::size_t read = piece.size(), written = kRoom;
            assert(LZ4F_getErrorCode(LZ4F_decompress(raw, buf.data(), &written, piece.data(), &read, nullptr)) ==
                   LZ4F_ERROR_decompressionState_needsReset);
        } else {
            assert(o && *o == done && out == a);
            assert(ours->write({}, out).value() == done && out == a); // an empty write changes nothing
        }
    }
    LZ4F_freeDecompressionContext(raw);
    return result;
}

// Fix 4: what a negative LZ4_decompress_safe result becomes.
LZ4F_ErrorEnum blockError(int raw) { return raw == -2 ? LZ4F_ERROR_dstCapacity_tooSmall : LZ4F_ERROR_decompressionFailed; }

int minusSeen[4] = {}; // how often C returned -1, -2, -3

void sameDecompressBlock(const Bytes& block, std::size_t maxSize)
{
    ++compared;
    Bytes want(maxSize + 1, 0xEE);
    const int raw = LZ4_decompress_safe(block.empty() ? "" : chars(block.data()), chars(want.data()),
                                        static_cast<int>(block.size()), static_cast<int>(maxSize));
    const auto ours = lz4::decompressBlock(block, maxSize);
    if (raw < 0) {
        ++errors;
        assert(raw >= -3);
        ++minusSeen[-raw];
        assert(!ours && is(ours.error(), blockError(raw)));
        return;
    }
    want.resize(static_cast<std::size_t>(raw));
    assert(ours && *ours == want);
}

Bytes sameCompressBlock(const Bytes& src)
{
    ++compared;
    Bytes want(static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(src.size()))));
    const int raw = LZ4_compress_default(chars(src.data()), chars(want.data()), static_cast<int>(src.size()),
                                         static_cast<int>(want.size()));
    assert(raw > 0);
    want.resize(static_cast<std::size_t>(raw));
    const auto ours = lz4::compressBlock(src);
    assert(ours && *ours == want);
    return want;
}

// Address space that must never be read: touching it crashes. nullptr if it cannot be reserved.
std::uint8_t* untouchable(std::size_t size)
{
#ifdef _WIN32
    return static_cast<std::uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS));
#else
    void* p = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<std::uint8_t*>(p);
#endif
}

void freeUntouchable(std::uint8_t* p, [[maybe_unused]] std::size_t size)
{
#ifdef _WIN32
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}

// The most memory this process has had so far.
std::size_t peakMemory()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS m{};
    assert(GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m));
    return m.PeakPagefileUsage;
#else
    rusage u{};
    assert(getrusage(RUSAGE_SELF, &u) == 0);
    return static_cast<std::size_t>(u.ru_maxrss) * 1024;
#endif
}

// Text goes in and comes out without a cast; every kind of input gives the same bytes.
void testText()
{
    using lz4::Input;
    const std::string text = "plain text, plain text";
    const Bytes data = bytes(text);
    const char literal[] = "plain text, plain text"; // its NUL is not data
    const Bytes packed = frame(data, prefs(0, false)), block = lz4::compressBlock(data).value();
    for (const Input in : {Input(text), Input(std::string_view(text)), Input(literal), Input(data), Input(In(data))}) {
        assert(in.size() == text.size());
        assert(lz4::compress(in).value() == packed && lz4::compressBlock(in).value() == block);
    }
    Bytes out, back;
    auto c = lz4::Compressor::create().value();
    lz4::orThrow(c.write("plain text, ", out));
    lz4::orThrow(c.write(std::string("plain text"), out));
    lz4::orThrow(c.finish(out));
    assert(lz4::Decompressor::create()->write(std::string(lz4::asText(out)), back).value());
    assert(lz4::asText(back) == text && lz4::asText(Bytes()).empty());
    assert(lz4::decompress(lz4::asText(packed), 100).value() == data);
    assert(lz4::decompressBlock(lz4::asText(block), 100).value() == data);

    const std::string zeros("a\0b", 3); // a NUL inside is data
    assert(Input(zeros).size() == 3 && Input(std::string()).empty() && Input().empty());
    const struct {
        char text[3], after[2];
    } noNul = {{'a', 'b', 'c'}, {'d', '\0'}};
    assert(Input(noNul.text).size() == 3); // not read past its end
    static const char blob[] = {1, 0, 2, 3};
    assert(Input("ab\0cd").size() == 5 && Input(blob).size() == 4 && Input("").empty()); // only the last NUL goes
    // Not a pointer: in compress(p, n) the size n would be the level.
    static_assert(!std::is_constructible_v<Input, const char*> && !std::is_constructible_v<Input, char*> &&
                  !std::is_constructible_v<Input, std::nullptr_t>);
    static_assert(!std::is_constructible_v<Input, char (&)[8]> && std::is_constructible_v<Input, const char (&)[8]>);
    static_assert(!std::is_constructible_v<Input, std::vector<int>> && !std::is_constructible_v<Input, int>);

    // Braces work as they do for a span.
    const std::uint8_t* p = data.data();
    assert(lz4::compress({p, data.size()}).value() == packed && lz4::compress({p, p + data.size()}).value() == packed);
    assert(lz4::compress({data}).value() == packed && lz4::compress({}).value() == frame({}, prefs(0, false)));
}

} // namespace

int main()
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif

    Bytes all256;
    for (int i = 0; i < 256; ++i)
        all256.push_back(static_cast<std::uint8_t>(i));
    const Bytes inputs[] = {
        {},                         // empty
        {0x00},                     // one byte
        bytes("hello"),             // too short to compress (under 13 bytes)
        all256,                     //
        Bytes(300, 'x'),            // a match length over 255
        textLike(kBlock - 1, 1),    // one byte under a block
        textLike(kBlock, 2),        // exactly one
        textLike(kBlock + 1, 3),    // one over
        pseudoRandom(kBlock, 4),    // incompressible: stored
        textLike(3 * kBlock + 5, 5) // linked blocks
    };

    // --- One-shot compress: every input x every level --------------------------------------------
    for (const Bytes& src : inputs)
        for (int level : kLevels)
            for (bool checksum : {false, true})
                sameCompress(src, level, checksum);

    // --- One-shot decompress: valid, cut, corrupt, foreign and multi-frame input -------------------
    const Bytes text = bytes("hello hello hello hello, lz4! hello hello hello hello, lz4!");
    std::vector<Bytes> streams;
    for (const Bytes& src : inputs) {
        streams.push_back(frame(src, prefs(0, false)));
        streams.push_back(frame(src, prefs(9, true)));
    }
    LZ4F_preferences_t full = prefs(0, true); // every optional header field and checksum
    full.frameInfo.contentSize = 1;           // LZ4F_compressFrame puts in the real size
    full.frameInfo.dictID = 0x12345678;       // only an id: the frame does not need the dictionary
    full.frameInfo.blockChecksumFlag = LZ4F_blockChecksumEnabled;
    full.frameInfo.blockMode = LZ4F_blockIndependent;
    LZ4F_preferences_t big = prefs(0, false); // 4 MB blocks: decoded through C's own buffer
    big.frameInfo.blockSizeID = LZ4F_max4MB;
    const Bytes z = frame(text, full), plain = frame(text, prefs(0, false)), empty = frame({}, prefs(0, false));
    const Bytes stored = frame(pseudoRandom(100, 6), full); // an uncompressed block with its checksum
    streams.push_back(frame(inputs[9], big));
    streams.push_back(frame(inputs[9], full));
    for (const Bytes& whole : {z, plain, stored, empty})
        for (std::size_t n = 0; n < whole.size(); ++n) // every cut, including none and part of the magic number
            streams.push_back(head(whole, n));
    for (std::size_t n : {std::size_t{100}, streams[19].size() / 2, streams[19].size() - 1})
        streams.push_back(head(streams[19], n));
    for (const Bytes& whole : {z, plain, stored})
        for (std::size_t i = 0; i < whole.size(); ++i) // every byte corrupted, three ways
            for (int mask : {0x01, 0x80, 0xFF}) {
                Bytes c = whole;
                c[i] = static_cast<std::uint8_t>(c[i] ^ mask);
                streams.push_back(std::move(c));
            }
    streams.push_back(bytes("PK\x03\x04 not lz4, but long enough for a header"));
    streams.push_back(cat({le32(0x184C2102), Bytes(20, 0)})); // the legacy format (lz4 -l): not supported by LZ4F
    // Several frames (fix 1), skippable frames, and what may follow the last one.
    const Bytes skip = cat({le32(0x184D2A50), le32(5), bytes("abcde")}), skipEmpty = cat({le32(0x184D2A5F), le32(0)});
    streams.push_back(cat({z, plain}));
    streams.push_back(cat({frame(inputs[9], big), plain, empty, z, frame(inputs[9], prefs(3, true))}));
    streams.push_back(cat({empty, empty}));
    streams.push_back(skip); // a skippable frame alone: whole, no output
    streams.push_back(skipEmpty);
    streams.push_back(cat({skip, z, skipEmpty, skip, plain, skip}));
    streams.push_back(head(skip, skip.size() - 1));                  // a cut skippable frame
    streams.push_back(cat({plain, head(skip, 6)}));                  // cut in its size field
    streams.push_back(cat({le32(0x184D2A50), le32(0xFFFFFFFF), z})); // says it is longer than the input
    streams.push_back(cat({plain, bytes("junk")}));                  // garbage after a frame: an error
    streams.push_back(cat({plain, bytes("junk, longer than a header")}));
    streams.push_back(cat({plain, Bytes(32, 0)}));
    streams.push_back(cat({plain, head(z, z.size() / 2)}));          // a cut second frame
    streams.push_back(cat({bytes("junk, longer than a header"), plain}));

    constexpr std::size_t kBig = 1 << 20; // more than any output here
    std::vector<std::size_t> sizes;       // output size of each stream, 64 if it fails
    int whole = 0;
    for (const Bytes& src : streams) {
        Bytes out;
        const bool ok = cDecompressAll(src, kBig, out) == LZ4F_OK_NoError;
        whole += ok;
        sizes.push_back(ok ? out.size() : 64);
    }
    for (std::size_t i = 0; i < streams.size(); ++i) {
        const std::size_t size = sizes[i];
        for (std::size_t maxSize : {std::size_t{0}, size - (size > 0), size, size + 1, kBig})
            sameDecompress(streams[i], maxSize);
    }
    std::printf("one-shot frames same as C API: %d cases (%d errors), %d of %d streams valid\n", compared, errors, whole,
                static_cast<int>(streams.size()));

    // --- Streaming compression: every input in pieces, with and without flushes ---------------------
    std::vector<Bytes> streamed;
    for (int level : {-5, 0, 2, 9, 12}) {
        const LZ4F_preferences_t p = prefs(level, level != 0);
        LZ4F_cctx* raw = nullptr;
        assert(!LZ4F_isError(LZ4F_createCompressionContext(&raw, LZ4F_VERSION)));
        auto ours = lz4::Compressor::create(level, level != 0);
        assert(ours);
        // One object for all: finish() ends a frame and the next write starts a new one.
        for (const Bytes& src : inputs)
            for (std::size_t inStep : {std::size_t{1}, std::size_t{4093}, kBlock - 1, kBlock, kBlock + 1, src.size()})
                for (int flushEvery : {0, 1, 3}) {
                    if (inStep == 0 || (src.size() > 1000 && inStep == 1))
                        continue; // a call per byte: slow and adds nothing over the small inputs
                    streamed.push_back(sameStreamCompress(raw, *ours, src, p, inStep, flushEvery));
                    assert(lz4::decompress(streamed.back(), src.size()).value() == src);
                }
        LZ4F_freeCompressionContext(raw);
    }
    {
        // finish() and flush() on a new object: an empty frame, a lone header.
        const Bytes emptyStream = streamFrame({}, prefs(0, false));
        auto c = lz4::Compressor::create();
        Bytes out;
        assert(c->finish(out) && out == emptyStream);
        out.clear();
        assert(c->flush(out) && out == head(emptyStream, 7) && c->finish(out) && out == emptyStream);
        // After flush() the other side has everything, before the frame ends.
        out.clear();
        assert(c->write(text, out) && out.size() == 7); // held back
        assert(c->flush(out));
        auto d = lz4::Decompressor::create();
        Bytes back;
        assert(d->write(out, back).value() == false && back == text);
        // A flush also empties what C holds back: the wrapper's count of it decides how much room C gets.
        out.clear();
        const In src(inputs[9]);
        auto c2 = lz4::Compressor::create();
        assert(c2->write(src.first(60'000), out) && c2->flush(out));
        assert(c2->write(src.subspan(60'000, 10'000), out) && c2->write(src.subspan(70'000, 60'000), out)); // fills a block
        assert(c2->write(src.subspan(130'000), out) && c2->finish(out));
        assert(lz4::decompress(out, src.size()).value() == inputs[9]);
    }

    // --- Streaming decompression: every stream in pieces ---------------------------------------------
    for (const Bytes& src : streams)
        for (std::size_t inStep : {std::size_t{1}, std::size_t{7}, std::size_t{4093}, SIZE_MAX}) {
            if (src.size() > 1000 && inStep < 1000)
                continue;
            Bytes out;
            sameStreamDecompress(src, inStep, out);
        }
    for (std::size_t i = 0; i < streamed.size(); i += 7) {
        Bytes out;
        assert(sameStreamDecompress(streamed[i], 4093, out) == LZ4F_OK_NoError);
    }
    {
        // maxOut counts what is already in `out`.
        for (std::size_t room : {std::size_t{0}, text.size() - 1, text.size(), text.size() + 1}) {
            auto d = lz4::Decompressor::create();
            Bytes out(10, 0xAA);
            const auto r = d->write(plain, out, 10 + room);
            if (room < text.size()) {
                assert(is(r.error(), LZ4F_ERROR_dstCapacity_tooSmall) && out == Bytes(10, 0xAA));
                assert(isDead(d->write(plain, out).error()));
            } else {
                assert(r.value() && out == cat({Bytes(10, 0xAA), text}));
            }
        }
        auto d = lz4::Decompressor::create();
        Bytes out(10, 0xAA);
        assert(is(d->write(plain, out, 9).error(), LZ4F_ERROR_dstCapacity_tooSmall) && out.size() == 10); // already over
    }

    // Moved-from objects, and objects after an exception (fix 3).
    {
        auto c = lz4::Compressor::create();
        auto d = lz4::Decompressor::create();
        assert(c && d);
        Bytes packed, back;
        assert(c->write(text, packed));
        lz4::Compressor c2 = std::move(*c); // in the middle of a frame
        lz4::Decompressor d2 = std::move(*d);
        Bytes none;
        assert(isDead(c->write(text, none).error()) && isDead(c->write({}, none).error()));
        assert(isDead(c->flush(none).error()) && isDead(c->finish(none).error()));
        assert(isDead(d->write(plain, none).error()) && isDead(d->write({}, none).error()) && none.empty());
        assert(c2.finish(packed) && packed == streamFrame(text, prefs(0, false)));
        assert(d2.write(packed, back).value() && back == text);
        // The same after an exception: here an output longer than any vector (the input is never read).
        const In absurd(text.data(), SIZE_MAX / 2 + 1);
        int caught = 0;
        try {
            (void)c2.write(absurd, none);
        } catch (const std::length_error&) {
            ++caught;
        }
        try {
            (void)d2.write(absurd, none);
        } catch (const std::length_error&) {
            ++caught;
        }
        assert(caught == 2 && none.empty());
        assert(isDead(c2.finish(none).error()) && isDead(d2.write(plain, none).error()));
        static_assert(!std::is_copy_constructible_v<lz4::Compressor> && !std::is_copy_assignable_v<lz4::Compressor>);
        static_assert(!std::is_copy_constructible_v<lz4::Decompressor> && !std::is_copy_assignable_v<lz4::Decompressor>);
    }
    std::printf("streams same as C API: %d cases (%d errors)\n", compared, errors);

    // --- Raw blocks ----------------------------------------------------------------------------------
    std::vector<std::pair<Bytes, std::size_t>> blocks; // a block and the size it decompresses to
    for (const Bytes& src : inputs)
        blocks.emplace_back(sameCompressBlock(src), src.size());
    const Bytes b = sameCompressBlock(text);
    for (std::size_t n = 0; n < b.size(); ++n) // every cut
        blocks.emplace_back(head(b, n), text.size());
    for (std::size_t i = 0; i < b.size(); ++i) // every value of every byte
        for (int v = 0; v < 256; ++v) {
            Bytes c = b;
            c[i] = static_cast<std::uint8_t>(v);
            blocks.emplace_back(std::move(c), text.size());
        }
    for (std::uint32_t seed = 0; seed < 3000; ++seed) // noise
        blocks.emplace_back(pseudoRandom(seed % 40, seed), std::size_t{100});
    blocks.emplace_back(Bytes(1000, 0xFF), std::size_t{100}); // the longest lengths a block can state
    blocks.emplace_back(cat({bytes("\x1Fx\x01"), {0x00}, Bytes(1000, 0xFF), bytes("\x01\x50" "abcde")}), std::size_t{100});
    for (const auto& [block, size] : blocks)
        for (std::size_t maxSize : {std::size_t{0}, std::size_t{1}, size - (size > 0), size, size + 1, size + 100,
                                    block.size() * 255, block.size() * 255 + 300})
            sameDecompressBlock(block, maxSize);
    assert(minusSeen[1] > 0 && minusSeen[2] > 0 && minusSeen[3] > 0); // every C error code was compared
    std::printf("all same as C API: %d cases (%d errors)\n", compared, errors);

    // A bomb of a block: 1 KB of lengths is 255 KB of output, close to the 255:1 limit decompressBlock counts on.
    {
        const std::size_t before = peakMemory();
        const Bytes bomb = lz4::compressBlock(Bytes(1'000'000, 0)).value();
        assert(bomb.size() < 1'000'000 / 250);
        assert(lz4::decompressBlock(bomb, SIZE_MAX).value() == Bytes(1'000'000, 0));
        assert(is(lz4::decompressBlock(bomb, 999'999).error(), LZ4F_ERROR_dstCapacity_tooSmall));

        // A small block never costs a huge maxSize: neither at the peak (2 GB without the 255:1 limit) nor in the result.
        const Bytes noise = pseudoRandom(1000, 1);
        const Bytes back = lz4::decompressBlock(lz4::compressBlock(noise).value(), SIZE_MAX).value();
        assert(back == noise && back.capacity() < 2000);
        assert(peakMemory() - before < 1 << 30);
    }
    // C tells foreign data from a frame only once it has 7 bytes; fewer look like a frame cut short.
    for (std::size_t n = 1; n <= 8; ++n)
        for (const Bytes& before : {Bytes{}, plain}) {
            const lz4::Error e = lz4::decompress(cat({before, Bytes(n, 'x')}), kBig).error();
            assert(n < 7 ? is(e, LZ4F_ERROR_io_read, kCut) : is(e, LZ4F_ERROR_frameType_unknown));
        }
    // Blocks and frames do not pass for each other. The frame's magic number read as a block starts
    // with a match before any output, so decompressBlock rejects every frame.
    for (const Bytes& src : inputs) {
        assert(is(lz4::decompressBlock(lz4::compress(src).value(), kBig).error(), LZ4F_ERROR_decompressionFailed));
        assert(!lz4::decompress(lz4::compressBlock(src).value(), kBig));
    }
    // An empty span with a NULL data() is an empty input.
    assert(lz4::compress(In{}).value() == empty && lz4::compressBlock(In{}).value() == Bytes{0});
    assert(lz4::compress(In{}, 0, true).value() == frame({}, prefs(0, true)));
    assert(is(lz4::decompress(In{}, 100).error(), LZ4F_ERROR_io_read, kCut));
    assert(is(lz4::decompressBlock(In{}, 100).error(), LZ4F_ERROR_decompressionFailed));

    // --- Fix 5: lengths over the int limits of the block API are refused before anything is read ---
    if constexpr (sizeof(std::size_t) > 4) {
        const std::size_t huge = std::size_t{UINT_MAX} + 2; // wraps to 1 in C's int length
        if (std::uint8_t* p = untouchable(huge)) {
            const In all(p, huge);
            assert(LZ4_compressBound(LZ4_MAX_INPUT_SIZE + 1) == 0); // C refuses it too, if it sees the real size
            for (std::size_t n : {std::size_t{LZ4_MAX_INPUT_SIZE} + 1, std::size_t{INT_MAX} + 1, huge})
                assert(is(lz4::compressBlock(all.first(n)).error(), LZ4F_ERROR_srcSize_tooLarge));
            for (std::size_t n : {std::size_t{INT_MAX} + 1, huge})
                assert(is(lz4::decompressBlock(all.first(n), 100).error(), LZ4F_ERROR_srcSize_tooLarge));
            freeUntouchable(p, huge);
            std::puts("over INT_MAX: checked");
        } else {
            std::puts("over INT_MAX: SKIPPED, could not reserve 4 GiB of address space");
        }
    }

    // --- Hostile frames --------------------------------------------------------------------------------
    {
        // A bomb stops at maxSize: 8 MB of zeros pack into about 32 KB.
        const Bytes bomb = lz4::compress(Bytes(8 << 20, 0)).value();
        assert(bomb.size() < 40'000);
        assert(is(lz4::decompress(bomb, 1 << 20).error(), LZ4F_ERROR_dstCapacity_tooSmall));
        assert(lz4::decompress(bomb, SIZE_MAX).value() == Bytes(8 << 20, 0));

        // A header that declares 2^63 bytes of content: never allocated (std::vector would throw), only checked.
        LZ4F_cctx* c = nullptr;
        assert(!LZ4F_isError(LZ4F_createCompressionContext(&c, LZ4F_VERSION)));
        LZ4F_preferences_t p = prefs(0, false);
        p.frameInfo.contentSize = 1ull << 63;
        Bytes liar(LZ4F_HEADER_SIZE_MAX);
        liar.resize(LZ4F_compressBegin(c, liar.data(), liar.size(), &p));
        LZ4F_freeCompressionContext(c);
        const Bytes body(plain.begin() + 7, plain.end()); // the blocks and end mark of a frame without that field
        liar.insert(liar.end(), body.begin(), body.end());
        assert(is(lz4::decompress(liar, 1 << 20).error(), LZ4F_ERROR_frameSize_wrong));

        // Many tiny frames after a big one take linear time. Zeroing the output buffer again for each
        // of them would be 200 000 x 8 MB and this test would run for minutes.
        Bytes many = bomb;
        for (int i = 0; i < 200'000; ++i)
            many.insert(many.end(), skipEmpty.begin(), skipEmpty.end());
        assert(lz4::decompress(many, 16 << 20).value().size() == 8 << 20);
    }

    // --- Errors: lz4::errc, the "lz4" category, orThrow ------------------------------------------------
    for (int code = 1; code < LZ4F_ERROR_maxCode; ++code)
        assert(std::error_code(code, lz4::category()).message().rfind("ERROR_", 0) == 0);
    for (int code : {INT_MIN, -1, 0, static_cast<int>(LZ4F_ERROR_maxCode), INT_MAX})
        assert(std::error_code(code, lz4::category()).message() == "Unspecified error code");
    static_assert(static_cast<int>(lz4::errc::generic) == 1 &&
                  static_cast<int>(lz4::errc::decompressionState_needsReset) + 1 == LZ4F_ERROR_maxCode); // a new lz4 code must be added to errc
    const lz4::Error e = lz4::decompress(bytes("not an lz4 frame at all"), 100).error();
    assert(e.code == lz4::errc::frameType_unknown && e.code != lz4::errc::io_read);
    assert(e.code.category().name() == std::string_view("lz4") && e.message == "ERROR_frameType_unknown");
    assert(lz4::orThrow(lz4::compress(text)) == plain);
    lz4::orThrow(lz4::Compressor::create()->finish(streamed[0])); // Result<void>
    bool thrown = false;
    try {
        lz4::orThrow(lz4::decompress(head(plain, 10), 100));
    } catch (const std::system_error& x) {
        thrown = x.code() == lz4::errc::io_read && std::string_view(x.what()).find(kCut) != std::string_view::npos;
    }
    assert(thrown);
    std::printf("error: %s\n", e.message.c_str());

    testText();
    std::puts("all tests passed");
}
