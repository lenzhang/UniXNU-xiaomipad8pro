/* SPDX-License-Identifier: MIT */
// One in-memory I_PCM macroblock per IDR. Link only the CPU codec and utilities.
// No device context, file demuxer or VideoToolbox session.
extern "C" {
#include <libavcodec/avcodec.h>
}

static void frame()
{
    auto* codec = avcodec_find_decoder_by_name("h264");
    auto* context = avcodec_alloc_context3(codec);
    auto* packet = av_packet_alloc();
    auto* picture = av_frame_alloc();
    if (!context || !codec || !packet || !picture)
        abort();
    context->thread_count = 1;
    context->get_format = [](AVCodecContext*, const AVPixelFormat* formats) {
        for (; *formats != AV_PIX_FMT_NONE; ++formats)
            if (*formats == AV_PIX_FMT_YUV420P)
                return *formats;
        return AV_PIX_FMT_NONE;
    };
    if (avcodec_open2(context, codec, nullptr) < 0)
        abort();

    auto* twin = texture({0, 0, 0, 256, 40});
    auto* y = texture({0, 0, 0, 256, 40});
    auto* unused = texture({0, 0, 0, 256, 40});
    DirectReach reach({});
    const auto& candidates = reach.through([NSSet setWithObject:twin]);
    std::vector<native::HandleRow> rows;
    for (NAMDirectTexture* t : candidates)
        rows.push_back({t.argumentID, t == y ? 1u : 2u, 0});
    std::vector<native::HandleRow> table(native::handle_table_rows(rows, UINT64_MAX));
    native::write_handle_table(table, rows);
    check(rows.size() == 2, "both aliases reachable");
    // The test consumer independently selects only the second record.
    const uint64_t args[] = {unused.argumentID, y.argumentID};
    unsigned reads[3]{};
    for (unsigned expected : {48, 192}) {
        int length = 0;
        if (fread(&length, sizeof length, 1, stdin) != 1 || av_new_packet(packet, length) < 0 ||
            fread(packet->data, 1, length, stdin) != size_t(length) || avcodec_send_packet(context, packet) < 0 ||
            avcodec_receive_frame(context, picture) < 0)
            abort();
        check(picture->width == 16 && picture->height == 16 && picture->format == AV_PIX_FMT_YUV420P,
              "software decode");
        const auto& row = table[uint32_t(args[1]) & (table.size() - 1)];
        unsigned sample = 0;
        if (row.id == args[1] && row.element == 1) {
            ++reads[row.element];
            sample = picture->data[0][7 * picture->linesize[0] + 10];
        }
        check(sample == expected, "second record reads current decoded luma");
        av_frame_unref(picture);
        av_packet_unref(packet);
    }
    check(reads[1] == 2 && reads[2] == 0, "only selected texture read by fixture");
    av_frame_free(&picture);
    av_packet_free(&packet);
    avcodec_free_context(&context);
}
