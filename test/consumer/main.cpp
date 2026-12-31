#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break lz4.hpp
#endif
#include <lz4.hpp>

int main()
{
    const lz4::Bytes data(1000, 'x');
    const auto packed = lz4::compress(data);
    if (!packed)
        return 1;
    const auto back = lz4::decompress(*packed, data.size());
    return back && *back == data ? 0 : 1;
}
