#include "media_clock.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int64_t MediaClockServo::at(int64_t raw) const {
    return m_.ref_media + std::llround(static_cast<double>(raw - m_.ref_raw) * m_.rate);
}

bool MediaClockServo::feed(int64_t raw_ns, int64_t phc_ns) {
    window_.emplace_back(raw_ns, phc_ns);
    while (window_.size() > 2 && static_cast<double>(raw_ns - window_.front().first) > rate_window_s * 1e9)
        window_.pop_front();

    // Rate over the window (endpoints: hardware-timestamped PHC reads are good to tens of ns, so
    // 8 s gives ~0.01 ppm); 1.0 until there is a second sample.
    double rate = 1.0;
    if (window_.size() >= 2) {
        const auto& [r0, p0] = window_.front();
        rate = static_cast<double>(phc_ns - p0) / static_cast<double>(raw_ns - r0);
    }

    if (!have_) {
        m_ = {raw_ns, phc_ns, rate};
        have_ = true;
        return true;
    }
    const int64_t err = phc_ns - at(raw_ns);
    last_err_ = err;
    if (std::llabs(err) > step_threshold_ns) {
        // The PHC moved (ptp4l step) or the rate estimate was far off: follow it, restart the rate.
        std::fprintf(stderr, "MediaClockServo: phase error %lld ns - re-anchoring (step)\n", static_cast<long long>(err));
        ++steps_;
        window_.clear();
        window_.emplace_back(raw_ns, phc_ns);
        m_ = {raw_ns, phc_ns, m_.rate};
        return true;
    }
    // Continuous: anchor where the current mapping is now; steer the phase error out over tau.
    const double correction = std::clamp(static_cast<double>(err) / (phase_time_constant_s * 1e9), -50e-6, 50e-6);
    m_ = {raw_ns, at(raw_ns), rate + correction};
    return true;
}

bool parse_boot_id(const char* text, uint8_t out[8]) {
    uint8_t id[16]{};
    int n = 0;
    for (const char* c = text; *c && *c != '\n'; ++c) {
        if (*c == '-') continue;
        const int v = (*c >= '0' && *c <= '9') ? *c - '0' : (*c >= 'a' && *c <= 'f') ? *c - 'a' + 10 : (*c >= 'A' && *c <= 'F') ? *c - 'A' + 10 : -1;
        if (v < 0 || n >= 32) return false;
        id[n / 2] = static_cast<uint8_t>((id[n / 2] << 4) | v);
        ++n;
    }
    if (n != 32) return false;
    std::memcpy(out, id, 8);
    return true;
}

bool host_boot_id(uint8_t out[8]) {
    char buf[64]{};
    const int fd = ::open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t n = ::read(fd, buf, sizeof buf - 1);
    ::close(fd);
    return n > 0 && parse_boot_id(buf, out);
}

MediaClockPublisher::~MediaClockPublisher() {
    if (rec_) munmap(rec_, sizeof(*rec_));
}

bool MediaClockPublisher::open() {
    int fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0 && errno == ENOENT) {
        // the domain directory does not exist yet (host boot): create it, like any MXL writer
        // would, so the record is there before the first MXL process looks for it
        const auto slash = path_.rfind('/');
        if (slash != std::string::npos && ::mkdir(path_.substr(0, slash).c_str(), 01777) == 0) {
            ::chmod(path_.substr(0, slash).c_str(), 01777);
            std::fprintf(stderr, "MediaClockPublisher: created %s\n", path_.substr(0, slash).c_str());
        }
        fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    }
    if (fd < 0) {
        std::fprintf(stderr, "MediaClockPublisher: open %s: %s\n", path_.c_str(), std::strerror(errno));
        return false;
    }
    fchmod(fd, 0644);
    if (ftruncate(fd, sizeof(mxlMediaClockRecord)) < 0) {
        std::perror("MediaClockPublisher: ftruncate");
        ::close(fd);
        return false;
    }
    void* p = mmap(nullptr, sizeof(mxlMediaClockRecord), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) {
        std::perror("MediaClockPublisher: mmap");
        return false;
    }
    rec_ = static_cast<mxlMediaClockRecord*>(p);
    boot_flag_ = host_boot_id(boot_id_) ? MXL_MEDIA_CLOCK_BOOT_ID : 0U;
    if (!boot_flag_) std::fprintf(stderr, "MediaClockPublisher: no boot id (/proc/sys/kernel/random/boot_id): the record carries none\n");
    // Keep a record written by an earlier run of this boot (readers keep holding over on it); stamp it ours.
    if (rec_->magic != MXL_MEDIA_CLOCK_MAGIC || rec_->version != MXL_MEDIA_CLOCK_VERSION) {
        std::memset(rec_, 0, sizeof(*rec_));
        rec_->version = MXL_MEDIA_CLOCK_VERSION;
        __atomic_store_n(&rec_->magic, MXL_MEDIA_CLOCK_MAGIC, __ATOMIC_RELEASE);
    }
    if (rec_->seq & 1U) rec_->seq++;  // a previous writer died mid-update
    // W-115: another boot's record, one without a boot id or one never disciplined is never continued
    // (its CLOCK_MONOTONIC_RAW reference is meaningless after a reboot): started fresh in place until
    // the first publish. Rate 1.0 from CLOCK_REALTIME + 37 s, unlocked, not disciplined: new readers do
    // not use it; an older reader (any rate > 0, and rate 0 read as time 0) gets a plausible guess.
    const bool same_boot = boot_flag_ && (rec_->flags & MXL_MEDIA_CLOCK_BOOT_ID) && std::memcmp(rec_->bootId, boot_id_, 8) == 0;
    if (!same_boot || !(rec_->flags & MXL_MEDIA_CLOCK_DISCIPLINED)) {
        timespec raw{}, rt{};
        clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
        clock_gettime(CLOCK_REALTIME, &rt);
        __atomic_add_fetch(&rec_->seq, 1U, __ATOMIC_RELEASE);  // odd: writing
        __atomic_thread_fence(__ATOMIC_RELEASE);
        rec_->flags = boot_flag_;
        std::memcpy(rec_->bootId, boot_id_, 8);
        rec_->refRawNs = raw.tv_sec * 1'000'000'000LL + raw.tv_nsec;
        rec_->refMediaNs = rt.tv_sec * 1'000'000'000LL + rt.tv_nsec + 37'000'000'000LL;
        rec_->rate = 1.0;
        rec_->updatedRawNs = rec_->refRawNs;
        rec_->disciplinedRawNs = 0;
        std::memset(rec_->gmIdentity, 0, 8);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_add_fetch(&rec_->seq, 1U, __ATOMIC_RELEASE);  // even: done
    }
    return true;
}

void MediaClockPublisher::publish(const MediaClockServo::Mapping& m, int64_t updated_raw, bool locked, uint64_t gmid) {
    if (!rec_) return;
    __atomic_add_fetch(&rec_->seq, 1U, __ATOMIC_RELEASE);  // odd: writing
    __atomic_thread_fence(__ATOMIC_RELEASE);
    rec_->refRawNs = m.ref_raw;
    rec_->refMediaNs = m.ref_media + tai_correction_ns_;
    rec_->rate = m.rate;
    rec_->updatedRawNs = updated_raw;
    // Disciplined only while ptp4l is locked (docs/MediaClock.md): then the PHC follows the grandmaster.
    // Not locked, the PHC free-runs (holdover on the NIC's oscillator): HOLD, and the last discipline
    // and its flag stay as they were, so readers age the holdover from it. A PHC never locked since a
    // reboot stays a fresh start (BOOT_ID without DISCIPLINED), which readers never use.
    uint32_t disc = rec_->flags & MXL_MEDIA_CLOCK_DISCIPLINED;
    if (locked) {
        rec_->disciplinedRawNs = updated_raw;
        disc = MXL_MEDIA_CLOCK_DISCIPLINED;
    }
    rec_->flags = (locked ? MXL_MEDIA_CLOCK_LOCKED : MXL_MEDIA_CLOCK_HOLD) | disc | boot_flag_;
    std::memcpy(rec_->gmIdentity, &gmid, 8);
    std::memcpy(rec_->bootId, boot_id_, 8);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_add_fetch(&rec_->seq, 1U, __ATOMIC_RELEASE);  // even: done
    last_write_raw_ = updated_raw;
    if (locked) last_lock_write_raw_ = updated_raw;
}

void MediaClockPublisher::heartbeat(int64_t raw_now) {
    if (!rec_ || raw_now - last_write_raw_ < 1'000'000'000LL) return;
    __atomic_add_fetch(&rec_->seq, 1U, __ATOMIC_RELEASE);  // odd: writing
    __atomic_thread_fence(__ATOMIC_RELEASE);
    rec_->updatedRawNs = raw_now;
    rec_->flags |= MXL_MEDIA_CLOCK_HOLD;
    // the PHC keeps failing: LOCKED cleared past the hold (as tsmclk does), so that older readers, which
    // know only LOCKED, stop reporting locked
    const int64_t since = raw_now - ((rec_->flags & MXL_MEDIA_CLOCK_DISCIPLINED) ? rec_->disciplinedRawNs : last_lock_write_raw_);
    if (since > hold_ns) rec_->flags &= ~MXL_MEDIA_CLOCK_LOCKED;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_add_fetch(&rec_->seq, 1U, __ATOMIC_RELEASE);  // even: done
    last_write_raw_ = raw_now;
}
