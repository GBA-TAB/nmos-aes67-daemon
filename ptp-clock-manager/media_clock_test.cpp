// Servo test: a simulated PHC at +27 ppm vs the raw clock, with read noise and one ptp4l step.
// MXL time must never go backwards, must follow the PHC to well under a microsecond once settled,
// and a step must be followed (one re-anchor), not smeared. The publisher adds the PHC's TAI
// correction (PTP-HARDENING 6.2) to refMediaNs and nothing else.
#undef NDEBUG  // the build is Release (-DNDEBUG): the checks below must run anyway
#include "media_clock.hpp"
#include <cassert>
#include <cstring>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <unistd.h>

int main() {
    MediaClockServo s;
    std::mt19937 rng(1);
    std::normal_distribution<double> noise(0.0, 30.0);  // 30 ns rms read noise
    const double ppm = 27.0;
    int64_t last_mxl = 0;
    double worst_settled = 0;
    int64_t step = 0;
    for (int i = 0; i < 8 * 120; ++i) {  // 2 minutes at 8 Hz
        const int64_t raw = 1'000'000'000LL + i * 125'000'000LL;
        if (i == 8 * 60) step = 5'000'000;  // ptp4l steps the PHC by 5 ms at t = 60 s
        const double phc_true = 1.79e18 + (raw - 1e9) * (1 + ppm * 1e-6) + step;
        s.feed(raw, static_cast<int64_t>(phc_true + noise(rng)));
        // MXL reads between updates: monotonic across updates
        for (int k = 0; k < 125; k += 25) {
            const auto& m = s.mapping();
            const int64_t r = raw + k * 1'000'000LL;
            const int64_t mxl = m.ref_media + std::llround((r - m.ref_raw) * m.rate);
            assert(mxl > last_mxl && "MXL time went backwards");
            last_mxl = mxl;
        }
        const double err = std::abs(static_cast<double>(s.last_phase_error_ns()));
        if ((i > 8 * 20 && i < 8 * 60) || i > 8 * 80) worst_settled = std::max(worst_settled, err);
    }
    std::printf("steps %u, worst settled phase error %.0f ns, rate %+.3f ppm\n", s.steps(), worst_settled, (s.mapping().rate - 1) * 1e6);
    assert(s.steps() == 1);
    assert(worst_settled < 500);
    assert(std::abs((s.mapping().rate - 1) * 1e6 - ppm) < 0.5);

    // UTC numbering on the wire: the record = PHC + 37 s, the rate and raw anchor unchanged
    const std::string path = "/dev/shm/media-clock-test-" + std::to_string(getpid());
    {
        MediaClockPublisher pub(path);
        const bool opened = pub.open();
        assert(opened);
        pub.set_tai_correction_ns(37'000'000'000LL);
        pub.publish(s.mapping(), s.mapping().ref_raw, true, 0);
        FILE* f = std::fopen(path.c_str(), "rb");
        mxlMediaClockRecord rec{};
        assert(f);
        const size_t n = std::fread(&rec, sizeof rec, 1, f);
        assert(n == 1);
        std::fclose(f);
        assert(rec.refMediaNs == s.mapping().ref_media + 37'000'000'000LL);
        assert(rec.refRawNs == s.mapping().ref_raw && rec.rate == s.mapping().rate);
        // W-115: the record carries this boot's id
        uint8_t own[8]{};
        const bool have = host_boot_id(own);
        assert(have);
        assert((rec.flags & MXL_MEDIA_CLOCK_BOOT_ID) && (rec.flags & MXL_MEDIA_CLOCK_LOCKED));
        assert(std::memcmp(rec.bootId, own, 8) == 0);
        // round 3: disciplined now, not holding
        assert((rec.flags & MXL_MEDIA_CLOCK_DISCIPLINED) && !(rec.flags & MXL_MEDIA_CLOCK_HOLD));
        assert(rec.disciplinedRawNs == s.mapping().ref_raw && rec.updatedRawNs == s.mapping().ref_raw);
        // the PHC gives no sample (source lost): the heartbeat once a second, HOLD, the mapping and discipline kept
        const int64_t t = s.mapping().ref_raw;
        pub.heartbeat(t + 500'000'000LL);  // within a second of the last write: nothing
        f = std::fopen(path.c_str(), "rb");
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        assert(rec.updatedRawNs == t && !(rec.flags & MXL_MEDIA_CLOCK_HOLD));
        for (int k = 1; k <= 5; ++k) pub.heartbeat(t + k * 1'000'000'000LL);
        f = std::fopen(path.c_str(), "rb");
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        assert((rec.flags & MXL_MEDIA_CLOCK_HOLD) && (rec.flags & MXL_MEDIA_CLOCK_LOCKED) && "within the 5 s hold: still LOCKED");
        for (int k = 6; k <= 13; ++k) pub.heartbeat(t + k * 1'000'000'000LL);
        f = std::fopen(path.c_str(), "rb");
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        assert(rec.updatedRawNs == t + 13'000'000'000LL && rec.disciplinedRawNs == t);
        assert((rec.flags & MXL_MEDIA_CLOCK_HOLD) && (rec.flags & MXL_MEDIA_CLOCK_DISCIPLINED));
        assert(!(rec.flags & MXL_MEDIA_CLOCK_LOCKED) && "PHC reads failing past the hold: LOCKED cleared for older readers");
        assert(rec.refRawNs == s.mapping().ref_raw && rec.rate == s.mapping().rate && rec.seq % 2 == 0);
        // ptp4l lost its master (the PHC free-runs): published, not locked, holding over
        pub.publish(s.mapping(), t + 14'000'000'000LL, false, 0);
        f = std::fopen(path.c_str(), "rb");
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        assert(!(rec.flags & MXL_MEDIA_CLOCK_LOCKED) && (rec.flags & MXL_MEDIA_CLOCK_HOLD));
        assert((rec.flags & MXL_MEDIA_CLOCK_DISCIPLINED) && rec.disciplinedRawNs == t && "unlocked: the last discipline kept");
        pub.publish(s.mapping(), s.mapping().ref_raw, true, 0);
    }
    {
        // W-115: a record of another boot (another boot id) is started fresh, never continued
        FILE* f = std::fopen(path.c_str(), "r+b");
        mxlMediaClockRecord rec{};
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        rec.bootId[0] ^= 0xff;
        std::rewind(f);
        assert(std::fwrite(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        MediaClockPublisher pub(path);
        const bool opened = pub.open();
        assert(opened);
        f = std::fopen(path.c_str(), "rb");
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        uint8_t own[8]{};
        host_boot_id(own);
        // a fresh start: rate 1.0 on CLOCK_REALTIME + 37 s (an older reader's guess is plausible, never time 0),
        // unlocked, not disciplined (new readers do not use it)
        timespec raw{}, rt{};
        clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
        clock_gettime(CLOCK_REALTIME, &rt);
        const int64_t raw_now = raw.tv_sec * 1'000'000'000LL + raw.tv_nsec, tai_guess = rt.tv_sec * 1'000'000'000LL + rt.tv_nsec + 37'000'000'000LL;
        assert(rec.rate == 1.0 && !(rec.flags & MXL_MEDIA_CLOCK_LOCKED) && (rec.flags & MXL_MEDIA_CLOCK_BOOT_ID));
        assert(!(rec.flags & MXL_MEDIA_CLOCK_DISCIPLINED) && rec.disciplinedRawNs == 0);
        const int64_t old_reader = rec.refMediaNs + static_cast<int64_t>((raw_now - rec.refRawNs) * rec.rate);
        assert(std::llabs(old_reader - tai_guess) < 1'000'000'000LL && "an older reader gets REALTIME + 37 s");
        assert(std::memcmp(rec.bootId, own, 8) == 0 && rec.seq % 2 == 0);
        // a fresh start of this boot (never disciplined) is started fresh again, not continued
        {
            MediaClockPublisher third(path);
            const bool o3 = third.open();
            assert(o3);
        }
        f = std::fopen(path.c_str(), "rb");
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        assert(rec.rate == 1.0 && !(rec.flags & MXL_MEDIA_CLOCK_DISCIPLINED));
        // round 4: a free-running PHC (ptp4l not locked since the reboot) is published, but stays a fresh start
        {
            MediaClockPublisher fr(path);
            const bool o4 = fr.open();
            assert(o4);
            fr.publish(s.mapping(), s.mapping().ref_raw, false, 0);
        }
        f = std::fopen(path.c_str(), "rb");
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        assert(!(rec.flags & MXL_MEDIA_CLOCK_DISCIPLINED) && !(rec.flags & MXL_MEDIA_CLOCK_LOCKED) && rec.disciplinedRawNs == 0);
        assert((rec.flags & MXL_MEDIA_CLOCK_BOOT_ID) && rec.rate == s.mapping().rate && "the PHC mapping, never used by new readers");
        // and one of this boot is continued (an earlier run's record stays as it was)
        pub.publish(s.mapping(), s.mapping().ref_raw, true, 0);
        MediaClockPublisher again(path);
        const bool reopened = again.open();
        assert(reopened);
        f = std::fopen(path.c_str(), "rb");
        assert(f && std::fread(&rec, sizeof rec, 1, f) == 1);
        std::fclose(f);
        assert(rec.rate == s.mapping().rate && (rec.flags & MXL_MEDIA_CLOCK_LOCKED));
        // the text forms
        uint8_t id[8]{};
        assert(parse_boot_id("0f6bc1d2-3e4f-4a5b-8c9d-0e1f2a3b4c5d\n", id) && id[0] == 0x0f && id[7] == 0x5b);
        assert(!parse_boot_id("0f6bc1d2-3e4f", id));
    }
    unlink(path.c_str());
    std::puts("PASS");
    return 0;
}
