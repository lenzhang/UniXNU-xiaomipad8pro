// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the flip trace (GopFlipTrace.h): the ring and its wrap (the newest records, oldest first, what a reader may have
// seen reused is dropped), the text's bound (every entry one line under kLineBytes, the whole trace under kTextBytes, a cut text
// still one line per entry and terminated), each suspicious counter on its own (a replaced surface still scanned at the
// completion, a second base in one frame, a cursor flush that took the mixer, a layer set change, a surface
// written while it was on the panel), the jobs' table by serial, and
// the period counters (take zeroes, peek does not).
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_flip_trace_host.cpp -o /tmp/gop_flip_trace_host && /tmp/gop_flip_trace_host
#include "GopFlipTrace.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace gopcompose::fliptrace;

int gFailures = 0;
void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++gFailures;
    }
}

Present frame(uint32_t baseID, uint32_t flush, uint32_t frameNo, uint32_t result = kPianoDpuFlipShown)
{
    Present p;
    p.kind = baseID ? Kind::base : Kind::boot;
    p.baseID = baseID;
    p.flushMask = flush;
    p.latchFrame = frameNo;
    p.result = uint8_t(result);
    p.latched = result == kPianoDpuFlipShown;
    return p;
}

Present cursor(uint8_t op, uint32_t flush, uint32_t frameNo, bool latched = true)
{
    Present p;
    p.kind = Kind::cursorOnly;
    p.cursorOp = op;
    p.flushMask = flush;
    p.latchFrame = frameNo;
    p.cursorResult = unsigned(latched ? PianoDpuCursorResult::shown : PianoDpuCursorResult::latch);
    p.latched = latched;
    return p;
}

JobInfo swap(uint32_t id, uint8_t layers, uint16_t kinds, uint32_t replaced = 0, uint32_t own = 0)
{
    JobInfo j;
    j.swapID = id;
    j.layers = layers;
    j.slotKinds = kinds;
    j.replacedID = replaced;
    j.ownID = own;
    return j;
}

constexpr uint16_t kindAt(unsigned slot, unsigned kind) { return uint16_t(kind << (3 * slot)); }
constexpr uint32_t kBase = 0x3, kCursor = kPianoDpuCursorPipeFlush, kMixer = (1u << 17) | (1u << 6) | (1u << 7);

// A ring filled with count records of base 1, 2, 3 ...: what a reader gets.
void testWrap()
{
    Ring r;
    std::vector<Entry> out(kCapacity + 4);
    uint64_t first = 0;
    check(r.snapshot(out.data(), kCapacity, &first) == 0 && first == 0, "an empty ring reads as empty");
    for (uint32_t i = 0; i < kCapacity + 10; ++i) r.record(frame(i + 1, kBase, 1000 + i), swap(i + 1, 1, kindAt(0, 1)), i);
    check(__atomic_load_n(&r.total, __ATOMIC_RELAXED) == kCapacity + 10, "total counts every present");
    const uint32_t n = r.snapshot(out.data(), kCapacity, &first);
    check(n == kCapacity - 1, "a full ring yields one less than its capacity (the record a reader may have seen reused)");
    check(first == 11, "the first record is the oldest still intact");
    check(out[0].baseID == 12 && out[0].swapID == 12 && out[n - 1].baseID == uint32_t(kCapacity + 10), "oldest first, the newest last");
    bool ordered = true;
    for (uint32_t i = 1; i < n; ++i) ordered &= out[i - 1].baseID + 1 == out[i].baseID && out[i - 1].machNs < out[i].machNs;
    check(ordered, "the records are in sequence, no gap");
    check(out[0].prevBaseID == 11 && out[0].flags == (kLatched | kBaseChanged), "each record names the base the latch before it showed");
    // A smaller reader buffer: the newest records.
    const uint32_t m = r.snapshot(out.data(), 40, &first);
    const uint64_t shortFirst = first;
    check(m == 40 && first == uint32_t(kCapacity + 10) - 40 && out[39].baseID == uint32_t(kCapacity + 10), "a short buffer gets the newest records");
    check(r.snapshot(out.data(), 0, &first) == 0, "a zero-length buffer reads nothing");
    check(r.snapshot(nullptr, 40, &first) == 0, "no buffer reads nothing");
    std::printf("wrap: %u of %u records after %u presents, first #%llu, a 40-record read starts at #%llu\n", n, unsigned(kCapacity),
                unsigned(kCapacity + 10), static_cast<unsigned long long>(11), static_cast<unsigned long long>(shortFirst));
}

void testFormattingBound()
{
    // The largest values every column can take.
    Entry e{};
    e.machNs = e.completeNs = ~0ull;
    e.swapID = e.baseID = e.prevBaseID = e.flushMask = e.latchFrame = e.latchUs = ~0u;
    e.slotKinds = kindAt(0, 4) | kindAt(1, 4) | kindAt(2, 4) | kindAt(3, 4);   // four videos: the longest kinds column
    e.kind = unsigned(Kind::cursorOnly);
    e.cursorOp = kOpShow | kOpHide | kOpMove | kOpImage;
    e.result = kPianoDpuFlipIndeterminate;
    e.cursorResult = unsigned(PianoDpuCursorResult::underrun);
    e.flags = kLatched | kBaseChanged | kSameFrame | kCursorMixer | kLayersChanged | kRetScanned | kOwnScanned | kFrameCovered;
    e.cursorHoldUs = ~0u;
    e.cursorArmed = e.cursorMerged = true;
    e.fence = e.wrote = e.wroteEnd = e.droppedNs = ~0ull;
    e.droppedID = e.droppedBase = ~0u;
    char line[kLineBytes];
    const size_t n = formatEntry(line, sizeof line, ~0ull, e);
    check(n < kLineBytes, "the largest entry fits one line");
    check(line[n - 1] == '\n' && line[n] == 0, "a line ends with its newline");
    char cut[64];
    formatEntry(cut, sizeof cut, 7, e);
    check(std::strlen(cut) == 63 && cut[62] == '\n' && cut[63] == 0, "an entry that does not fit is cut and still ends its line");
    std::vector<Entry> all(kCapacity, e);
    uint64_t counts[unsigned(Count::count)];
    for (auto &c : counts) c = ~0ull;
    std::vector<char> text(kTextBytes + 1);
    const size_t used = formatAll(text.data(), kTextBytes, all.data(), kCapacity, ~0ull, ~0ull, ~0ull, counts);
    check(used < kTextBytes, "the fullest trace fits its text buffer");
    check(text[used] == 0, "the text is terminated");
    unsigned lines = 0;
    size_t longest = 0, at = 0, head = 0;
    for (size_t i = 0; i < used; ++i)
        if (text[i] == '\n') {
            ++lines;
            if (lines == 1) head = i + 1;
            else longest = i - at > longest ? i - at : longest;
            at = i + 1;
        }
    check(lines == 1 + kCapacity && at == used, "the header and every record are one line each");
    check(head <= kHeadBytes && longest + 1 <= kLineBytes, "no line is longer than its bound");
    check(std::strstr(text.data(), "#18446744073709551615 t=") != nullptr, "a record names its sequence and time");
    check(std::strstr(text.data(), "complete=18446744073709.709551") != nullptr, "a record names its completion time on the present clock");
    check(std::strstr(text.data(), "kinds=vvvv op=shmi res=indeterminate cur=underrun covered=1 flags=LBFCYRO") != nullptr,
          "the columns print their largest, including fence coverage");
    // A buffer too small for everything: full to its last byte, terminated, every line whole up to the cut.
    std::vector<char> small(2000);
    const size_t cutUsed = formatAll(small.data(), small.size(), all.data(), kCapacity, 5, ~0ull, ~0ull, counts);
    check(cutUsed == small.size() - 1, "a cut text fills its buffer and reports the terminator's index");
    check(small[cutUsed] == 0 && small[cutUsed - 1] == '\n', "a cut text is terminated after a whole line");
    check(std::strstr(small.data(), "first #5") != nullptr && std::strstr(small.data(), "#5 ") != nullptr &&
              std::strstr(small.data(), "#200 ") == nullptr,
          "a cut text keeps its header and whole records from the first");
    unsigned smallLines = 0;
    for (size_t i = 0; i < cutUsed; ++i) smallLines += small[i] == '\n';
    check(smallLines >= 2 && smallLines < 1 + kCapacity, "the header and the records that fit, each one line");
    std::printf("format: the largest line %zu bytes of %u, the fullest trace %zu bytes of %u, %zu bytes in a %zu buffer\n", longest + 1,
                unsigned(kLineBytes), used, unsigned(kTextBytes), cutUsed, small.size() - 1);
}

void testRetScanned()
{
    Ring r;
    // A flip that latched: its swap completes afterwards, the surface it replaced is gone from the panel, its own is scanned.
    const uint64_t e1 = r.record(frame(8, kBase, 100), swap(1, 1, kindAt(0, 1), 7, 8), 1000);
    check(!r.complete(swap(1, 1, kindAt(0, 1), 7, 8), e1, 1500), "a flipped swap's completion is not suspicious");
    Entry out[4];
    uint64_t first = 0;
    check(r.snapshot(out, 4, &first) == 1 && out[0].flags == (kLatched | kBaseChanged | kOwnScanned), "its own surface scanned is marked, not counted");
    check(out[0].completeNs == 1500, "the completion carries the same mach-absolute nanosecond clock as the present");
    uint64_t c[unsigned(Count::count)];
    r.peek(c);
    check(c[unsigned(Count::completions)] == 1 && c[unsigned(Count::retScanned)] == 0, "one completion judged, none suspicious");
    // The job ended without a new latch (the frame before is still scanned): the surface the swap replaced is the one scanned.
    check(r.complete(swap(2, 1, kindAt(0, 1), 8, 9), kNoEntry, 1600) == true, "a completion over the replaced surface is suspicious");
    r.snapshot(out, 4, &first);
    check(out[0].flags == (kLatched | kBaseChanged | kOwnScanned), "without an entry of this swap nothing is marked");
    // With the swap's own entry: marked there (its own surface 9 was never latched: scanned is still 8).
    const uint64_t e2 = r.record(frame(9, kBase, 101, kPianoDpuFlipOff), swap(3, 1, kindAt(0, 1), 8, 9), 2000);   // refused
    check(r.complete(swap(3, 1, kindAt(0, 1), 8, 9), e2, 2500) == true, "the refused flip's swap completes over the replaced surface");
    r.snapshot(out, 4, &first);
    check(out[1].flags == kRetScanned && out[1].result == kPianoDpuFlipOff, "marked on its own record (not latched)");
    // An entry that is gone (reused) or another swap's: counted, not marked.
    const uint64_t e3 = r.record(frame(10, kBase, 102, kPianoDpuFlipOff), swap(4, 1, kindAt(0, 1), 8, 10), 3000);
    check(r.complete(swap(5, 1, kindAt(0, 1), 8, 10), e3, 3500) == true, "another swap's entry: counted");
    r.snapshot(out, 4, &first);
    check(out[2].flags == 0, "... and not marked on it");
    check(r.complete(swap(6, 1, kindAt(0, 1), 8, 10), e3 - kCapacity, 3600) == true, "an entry the ring reused long ago: counted");
    // A swap that carries no layer 0 (a cursor swap) hands no base back: nothing to judge.
    check(!r.complete(swap(7, 2, kindAt(1, 2)), kNoEntry, 1600), "a cursor swap replaces no base");
    r.peek(c);
    check(c[unsigned(Count::retScanned)] == 4 && c[unsigned(Count::completions)] == 6, "four suspicious completions of six");
    std::printf("ret_scanned: %llu of %llu completions\n", static_cast<unsigned long long>(c[unsigned(Count::retScanned)]),
                static_cast<unsigned long long>(c[unsigned(Count::completions)]));
}

void testCompletionTime()
{
    Ring r;
    const JobInfo job = swap(1, 1, kindAt(0, 1));
    const uint64_t entry = r.record(frame(8, kBase, 100), job, 100000000);
    check(!r.complete(job, entry, 123456789), "an ordinary completion has no suspicious flags");
    const uint64_t unfinished = r.record(frame(9, kBase, 101), swap(2, 1, kindAt(0, 1)), 200000000);
    (void)unfinished;
    Entry out[2];
    uint64_t first = 0;
    check(r.snapshot(out, 2, &first) == 2, "the completed and pending entries read together");
    check(out[0].completeNs == 123456789 && out[1].completeNs == 0, "completion time is per entry; pending is zero");
    char line[kLineBytes];
    formatEntry(line, sizeof line, first, out[0]);
    check(std::strstr(line, "t=100.100000 complete=123.123456 swap=1") != nullptr,
          "the text prints present and completion on one clock, in milliseconds and microseconds");
    formatEntry(line, sizeof line, first + 1, out[1]);
    check(std::strstr(line, "complete=0.000000") != nullptr, "an entry not completed yet prints a zero completion");
    uint64_t c[unsigned(Count::count)];
    r.peek(c);
    check(c[unsigned(Count::completions)] == 1 && c[unsigned(Count::retScanned)] == 0,
          "timestamping does not change completion safety counters");
    std::puts("completion time: per-entry mach-absolute ns, zero while pending");
}

void testSameFrame()
{
    Ring r;
    uint64_t c[unsigned(Count::count)];
    r.record(frame(2, kBase, 100), JobInfo{}, 1);
    r.record(frame(3, kBase, 101), JobInfo{}, 2);   // the counter moved: alive
    r.record(frame(4, kBase, 101), JobInfo{}, 3);   // a second base in the frame the previous base latched in
    r.record(cursor(kOpMove, kCursor, 101), JobInfo{}, 4);   // a cursor in the same frame: not a base
    r.record(frame(0, kBase, 101), JobInfo{}, 5);    // back to the boot framebuffer in the same frame: a base change too
    r.peek(c);
    check(c[unsigned(Count::sameFrame)] == 2, "two bases latched in one frame, the boot framebuffer's return included");
    // A still counter never counts (the first change is against the boot framebuffer, then the counter is seen never to move).
    Ring s;
    for (int i = 0; i < 5; ++i) s.record(frame(uint32_t(i + 1), kBase, 500), JobInfo{}, uint64_t(i));
    s.peek(c);
    check(c[unsigned(Count::sameFrame)] == 0, "a frame counter that never moves says nothing");
    // The same surface latched again (a reshow) is no base change.
    Ring t;
    t.record(frame(2, kBase, 100), JobInfo{}, 1);
    t.record(frame(2, kBase, 100), JobInfo{}, 2);
    t.peek(c);
    check(c[unsigned(Count::sameFrame)] == 0, "the same base in the same frame is not a second base");
    std::printf("same_frame: counted with a moving counter only\n");
}

void testCursorMixer()
{
    Ring r;
    uint64_t c[unsigned(Count::count)];
    r.record(cursor(kOpMove, kCursor, 100), JobInfo{}, 1);                  // a move: its pipe alone
    r.record(cursor(kOpMove | kOpImage, kCursor, 101), JobInfo{}, 2);       // an image: its pipe alone
    r.record(cursor(kOpShow, kCursor | kMixer, 102), JobInfo{}, 3);         // a show: the mixer stages with it
    r.record(cursor(kOpHide, kCursor | kMixer, 103), JobInfo{}, 4);         // a hide: the same
    r.record(cursor(kOpShow, kCursor | kMixer, 103, false), JobInfo{}, 5);  // refused: nothing latched
    r.record(frame(5, kBase | kMixer, 104), JobInfo{}, 6);                  // a frame flushes the base: not a cursor flush
    r.peek(c);
    check(c[unsigned(Count::cursorMixer)] == 2 && c[unsigned(Count::cursorOnly)] == 5 && c[unsigned(Count::refused)] == 1,
          "a show and a hide took the mixer; a move, an image, a refused update and a frame did not count");
    Entry out[8];
    uint64_t first = 0;
    const uint32_t n = r.snapshot(out, 8, &first);
    check(n == 6 && out[2].flags == (kLatched | kCursorMixer) && out[2].cursorOp == kOpShow && out[3].flags == (kLatched | kCursorMixer),
          "the entries carry the flag with their op");
    check(out[5].kind == unsigned(Kind::base) && out[5].flushMask == (kBase | kMixer), "a base present with the mixer bits is a base present");
    std::printf("cursor_mixer: %llu of %llu cursor presents\n", static_cast<unsigned long long>(c[unsigned(Count::cursorMixer)]),
                static_cast<unsigned long long>(c[unsigned(Count::cursorOnly)]));
}

void testLayers()
{
    Ring r;
    uint64_t c[unsigned(Count::count)];
    const uint16_t base = kindAt(0, 1), baseCursor = kindAt(0, 1) | kindAt(1, 2), baseOther = kindAt(0, 1) | kindAt(2, 3), baseVideo = kindAt(0, 1) | kindAt(3, 4);
    r.record(frame(10, kBase, 100), swap(1, 1, base), 1);
    r.record(frame(11, kBase, 101), swap(2, 3, baseCursor), 2);   // the cursor's slot is not part of the set
    r.record(cursor(kOpMove, kCursor, 101), swap(2, 3, baseCursor), 3);   // the same swap again: compared once
    r.record(cursor(kOpMove, kCursor, 101), swap(3, 2, kindAt(1, 2)), 4);   // a cursor swap: no layer 0, not compared
    r.record(frame(12, kBase, 102), swap(4, 5, baseOther), 5);    // a second layer arrived
    r.record(frame(13, kBase, 103), swap(5, 9, baseVideo), 6);    // and another kind
    r.record(frame(14, kBase, 104), swap(5, 9, baseVideo), 7);    // the same swap: not compared again
    r.peek(c);
    check(c[unsigned(Count::layersChanged)] == 2, "two changes of the set of layers other than the cursor's");
    Entry out[8];
    uint64_t first = 0;
    r.snapshot(out, 8, &first);
    check(out[4].flags == (kLatched | kBaseChanged | kLayersChanged) && out[5].flags == out[4].flags && out[6].flags == (kLatched | kBaseChanged),
          "marked on the first present of the swap that brought them");
    check(out[1].layers == 3 && out[1].slotKinds == baseCursor && out[3].swapID == 3, "the record keeps the swap's mask and kinds");
    std::printf("layers: %llu changes\n", static_cast<unsigned long long>(c[unsigned(Count::layersChanged)]));
}

void testJobTable()
{
    JobTable t;
    check(t.get(1).swapID == 0, "an empty table knows no job");
    const JobInfo a = swap(41, 1, kindAt(0, 1), 40, 41), b = swap(58, 3, kindAt(0, 1) | kindAt(1, 2), 57, 58);
    t.put(1, a);
    t.put(17, b);   // the same slot as 1 (17 & 7 == 1): the serial tells them apart
    check(t.get(1).swapID == 0 && t.get(17).swapID == 58 && t.get(17).replacedID == 57, "a reused entry answers only its own serial");
    t.put(9, a);
    check(t.get(9).swapID == 41 && t.get(2).swapID == 0, "the other serials are none");
    std::printf("job table: by serial, a reused entry is none for the old serial\n");
}

void testFenceCoverage()
{
    Ring r;
    Present covered = frame(3, kBase, 100);
    covered.frameCovered = true;
    r.record(covered, swap(1, 1, kindAt(0, 1)), 1);
    r.record(frame(4, kBase, 101), swap(2, 1, kindAt(0, 1)), 2);
    Entry out[2];
    uint64_t first = 0;
    check(r.snapshot(out, 2, &first) == 2 && (out[0].flags & kFrameCovered) && !(out[1].flags & kFrameCovered),
          "each present keeps its own producer-fence coverage without growing the record");
    char line[kLineBytes];
    formatEntry(line, sizeof line, first, out[0]);
    check(std::strstr(line, "covered=1") != nullptr, "a covered present is explicit in the sysctl text");
    formatEntry(line, sizeof line, first + 1, out[1]);
    check(std::strstr(line, "covered=0") != nullptr, "an uncovered offer or boot return is explicit too");
    std::puts("fence coverage: per-present covered=1/0");
}

void testCursorCommit()
{
    Ring r;
    Present p = cursor(kOpMove, kBase | kCursor, 100);
    p.kind = Kind::both;
    for (uint32_t us : {1u, 249u, 250u, 999u, 1000u, 3999u, 4000u, 7999u, 8000u}) {
        p.cursorHoldUs = us;
        r.record(p, {}, 100);
    }
    p.cursorOp |= kOpImage;
    r.record(p, {}, 100);
    p = cursor(kOpMove, kCursor, 100);
    p.cursorArmed = true;
    r.record(p, {}, 100);
    uint64_t c[unsigned(Count::count)];
    r.peek(c);
    check(c[unsigned(Count::cursorMerged)] == 9 && c[unsigned(Count::cursorHeld)] == 9 &&
          c[unsigned(Count::heldBelow250)] == 2 && c[unsigned(Count::heldBelow1000)] == 2 &&
          c[unsigned(Count::heldBelow4000)] == 2 && c[unsigned(Count::heldBelow8000)] == 2 &&
          c[unsigned(Count::heldAtLeast8000)] == 1,
          "the cursor commit histogram counts moves and distinguishes bucket boundaries");
    char line[kLineBytes];
    formatEntry(line, sizeof line, 0, r.slots[8]);
    check(std::strstr(line, "arm=0 merged=1 hold_us=8000"), "the ring carries a merged cursor's own hold time");
    formatEntry(line, sizeof line, 0, r.slots[10]);
    check(std::strstr(line, "arm=1 merged=0 hold_us=0"), "an immediate arm names its arming frame");
}

// A surface written while it is on the panel (W-457): who drew it, seen when the present returned and when the next base replaced it.
void testWritten()
{
    Ring r;
    const auto show = [&](uint32_t id, uint64_t fence, uint64_t wrote, uint64_t before, uint32_t result = kPianoDpuFlipShown) {
        Present p = frame(id, kBase, id, result);
        p.fence = fence;
        p.wrote = wrote;
        if (p.latched) r.replaced(before);
        return r.record(p, {}, 1);
    };
    uint64_t c[unsigned(Count::count)];
    const auto written = [&] { r.peek(c); return c[unsigned(Count::written)]; };
    show(1, 10, 10, 0);
    show(2, 12, 12, 10);
    check(written() == 0 && r.slots[0].wroteEnd == 10, "a surface nobody draws while it is shown is not counted");
    show(3, 14, 15, 13);   // 2 was drawn again before 3 replaced it; 3's own work was still coming
    check(written() == 2 && r.slots[1].wroteEnd == 13, "drawn while it was shown, and drawn as it came");
    check(r.slots[2].fence == 14 && r.slots[2].wrote == 15 && !r.slots[2].wroteEnd, "a surface still on the panel has no end yet");
    r.record(cursor(kOpMove, kCursor, 3), {}, 1);
    show(4, 16, 17, 0, kPianoDpuFlipFault);
    check(written() == 2 && !r.slots[2].wroteEnd, "a cursor and a refused frame leave the one before on the panel");
    show(0, 0, 0, 15);     // the boot framebuffer: no surface
    check(written() == 2 && r.slots[2].wroteEnd == 15, "one surface is counted once");
    show(5, 0, 9, 0);
    show(6, 20, 20, 30);
    check(written() == 2, "a frame without a fence says nothing");
    for (uint32_t i = 0; i < kCapacity; ++i) r.record(cursor(kOpMove, kCursor, 6), {}, 1);
    show(7, 21, 21, 22);
    check(written() == 3, "counted though the present's own entry was reused");
    for (const Entry &e : r.slots) check(!e.wroteEnd, "... and no other entry is marked");
    char line[kLineBytes];
    Entry e{};
    e.fence = 14, e.wrote = 15, e.wroteEnd = 16;
    formatEntry(line, sizeof line, 0, e);
    check(std::strstr(line, "hold_us=0 fence=14 wrote=15 wrote_end=16 dropped=0 "), "the fence and the writers");
    JobInfo after = swap(42, 1, kindAt(0, 1));
    after.droppedID = 41, after.droppedBase = 7, after.droppedNs = 12345678000ull;
    formatEntry(line, sizeof line, 0, r.slots[r.record(frame(5, kBase, 9), after, 1) & (kCapacity - 1)]);
    check(std::strstr(line, " dropped=41 drop_base=00000007 drop_t=12345.345678\n"), "the swap that ended unshown before this one ends the line");
    std::puts("written: a surface drawn while it is on the panel, once each");
}

void testCounters()
{
    Ring r;
    uint64_t c[unsigned(Count::count)];
    r.record(frame(3, kBase, 100), swap(1, 1, kindAt(0, 1), 2, 3), 1);
    r.record(cursor(kOpHide, kCursor, 100), JobInfo{}, 2);
    r.record(frame(4, kBase, 101, kPianoDpuFlipOff), JobInfo{}, 3);
    r.peek(c);
    check(c[unsigned(Count::presents)] == 3 && c[unsigned(Count::base)] == 2 && c[unsigned(Count::cursorOnly)] == 1 && c[unsigned(Count::refused)] == 1,
          "peek reads the period's counters (an update that hides is a cursor-only present; a refused frame is a base present)");
    r.take(c);
    check(c[unsigned(Count::presents)] == 3, "take reads them too");
    r.take(c);
    check(c[unsigned(Count::presents)] == 0 && c[unsigned(Count::base)] == 0, "... and zeroes them for the next line");
    check(__atomic_load_n(&r.total, __ATOMIC_RELAXED) == 3, "the ring itself is not touched");
    r.record(frame(5, kBase, 102), swap(2, 1, kindAt(0, 1)), 4);
    r.peek(c);
    check(c[unsigned(Count::presents)] == 1, "the next period counts on");
}

}  // namespace

int main()
{
    static_assert(sizeof(Entry) == 96, "the record the sysctl's text is formatted from");
    static_assert(kCapacity == 256 && (kCapacity & (kCapacity - 1)) == 0, "a power of two: the ring's mask");
    testWrap();
    testFormattingBound();
    testRetScanned();
    testCompletionTime();
    testSameFrame();
    testCursorMixer();
    testLayers();
    testJobTable();
    testFenceCoverage();
    testCursorCommit();
    testWritten();
    testCounters();
    if (gFailures) {
        std::printf("NativeGopDisplay flip trace host tests: %d FAILED\n", gFailures);
        return 1;
    }
    std::printf("NativeGopDisplay flip trace host tests: all passed\n");
    return 0;
}
