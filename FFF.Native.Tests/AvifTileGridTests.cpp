// Exercise the FFmpeg stream-group API used to describe an AVIF tile grid.
// No media, graphics device, filesystem fixture, or player session is needed.
#include "3FP/Core/AvifTileGridComposer.h"

extern "C" {
#include <libavutil/mem.h>
}

#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace {
void Check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
}

int main() try {
    const auto release = [](AVFormatContext* format) { avformat_free_context(format); };
    std::unique_ptr<AVFormatContext, decltype(release)> format(avformat_alloc_context(), release);
    Check(format != nullptr, "format allocation failed");
    auto* first = avformat_new_stream(format.get(), nullptr);
    auto* unrelated = avformat_new_stream(format.get(), nullptr);
    auto* second = avformat_new_stream(format.get(), nullptr);
    Check(first && unrelated && second, "stream allocation failed");
    first->codecpar->format = second->codecpar->format = AV_PIX_FMT_YUV420P;
    auto* group = avformat_stream_group_create(format.get(), AV_STREAM_GROUP_PARAMS_TILE_GRID, nullptr);
    Check(group != nullptr, "tile group allocation failed");
    // Group order deliberately differs from format stream order.
    Check(avformat_stream_group_add_stream(group, second) == 0 &&
        avformat_stream_group_add_stream(group, first) == 0, "adding tile streams failed");
    auto* grid = group->params.tile_grid;
    Check(grid != nullptr, "tile parameters missing");
    grid->nb_tiles = 2;
    grid->coded_width = 128;
    grid->coded_height = 64;
    grid->width = 120;
    grid->height = 60;
    grid->horizontal_offset = 8;
    grid->vertical_offset = 4;
    grid->offsets = static_cast<decltype(grid->offsets)>(av_calloc(2, sizeof(*grid->offsets)));
    Check(grid->offsets != nullptr, "tile offsets allocation failed");
    grid->offsets[0].idx = 1;
    grid->offsets[0].horizontal = 8;
    grid->offsets[0].vertical = 4;
    grid->offsets[1].idx = 0;
    grid->offsets[1].horizontal = 72;
    grid->offsets[1].vertical = 4;
    const std::uint8_t expectedBackground[] = {10, 20, 30, 40};
    std::memcpy(grid->background, expectedBackground, sizeof(expectedBackground));

    std::int32_t width = 0, height = 0;
    std::vector<AvifTileGridComposer::Tile> tiles;
    std::uint8_t background[4]{};
    const auto describe = [&] {
        return AvifTileGridComposer::Describe(format.get(), width, height, tiles, background);
    };
    Check(describe(), "valid stream-entry tile grid rejected");
    Check(width == 120 && height == 60, "presentation crop lost");
    Check(tiles.size() == 2 && tiles[0].streamIndex == 0 && tiles[1].streamIndex == 2,
        "group stream indexes were confused with format stream indexes");
    Check(tiles[0].left == 0 && tiles[0].top == 0 && tiles[1].left == 64 && tiles[1].top == 0,
        "tile placement or crop origin lost");
    Check(std::memcmp(background, expectedBackground, sizeof(background)) == 0,
        "background colour lost");

    grid->offsets[1].idx = 2;
    Check(!describe(), "out-of-range group stream index accepted");
    grid->offsets[1].idx = 0;
    second->codecpar->format = AV_PIX_FMT_YUV444P;
    Check(!describe(), "mixed tile pixel formats accepted");
    second->codecpar->format = AV_PIX_FMT_YUV420P;

    auto* savedStream = group->entries[0]->stream;
    group->entries[0]->stream = nullptr;
    const bool nullStreamAccepted = describe();
    group->entries[0]->stream = savedStream;
    Check(!nullStreamAccepted, "null stream entry accepted");
    auto** savedEntries = group->entries;
    group->entries = nullptr;
    const bool missingEntriesAccepted = describe();
    group->entries = savedEntries;
    Check(!missingEntriesAccepted, "missing entry array accepted");

    grid->width = grid->height = 0;
    Check(describe() && width == 120 && height == 60, "coded-canvas fallback crop lost");
    std::puts("PASS AVIF tile stream entries, reordered streams, crop, background, and invalid-entry guards");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "FAIL AVIF tile grid: %s\n", error.what());
    return 1;
}
