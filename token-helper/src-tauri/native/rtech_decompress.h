#pragma once
// RTech pak decompression (rtech_decompress.cpp, GPL-3.0, from LegionPlus).
#include <cstddef>
#include <cstdint>
#include <vector>

// Decompresses a Titanfall 2 v7 pak (header flag 0x100) into `out`, with the
// compression flag cleared; an uncompressed pak is copied. False when the
// data isn't a pak this can decompress.
bool RtechDecompressPak(const std::uint8_t* data, std::size_t size, std::vector<std::uint8_t>& out);
