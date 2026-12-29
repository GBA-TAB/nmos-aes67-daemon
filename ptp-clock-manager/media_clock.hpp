#pragma once
#include <cstdint>
#include <deque>
#include <string>
#include <utility>

/*
 * Publisher of MXL's media clock record (mxl/mediaclock.h in GBA-TAB/mxl, MXL_MEDIA_CLOCK): MXL
 * time from PTP instead of the NTP-steered system clock. The layout below must match that header
 * (magic + version are checked by readers).
 */
#define MXL_MEDIA_CLOCK_MAGIC   0x434D584DU
#define MXL_MEDIA_CLOCK_VERSION 1U
#define MXL_MEDIA_CLOCK_LOCKED  0x1U
/* bootId holds the publisher's boot id (W-115): readers with another boot id never use the record */
#define MXL_MEDIA_CLOCK_BOOT_ID 0x2U
/* disciplinedRawNs holds the mapping's last discipline; with BOOT_ID and without it, a fresh start (not used) */
#define MXL_MEDIA_CLOCK_DISCIPLINED 0x4U
/* the publisher holds over: its source (the PHC, or ptp4l's lock) is lost */
#define MXL_MEDIA_CLOCK_HOLD 0x8U

extern "C" {
struct mxlMediaClockRecord {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;          /* seqlock: odd while writing */
    uint32_t flags;
    int64_t  refRawNs;     /* CLOCK_MONOTONIC_RAW at the reference point */
    int64_t  refMediaNs;   /* media (PTP) time at the reference point */
    double   rate;         /* media ns per CLOCK_MONOTONIC_RAW ns */
    int64_t  updatedRawNs;      /* the last write: the heartbeat (at least once a second in every state) */
    uint8_t  gmIdentity[8];
    uint8_t  bootId[8];         /* this boot's id (boot_id's first 16 hex digits) with MXL_MEDIA_CLOCK_BOOT_ID */
    int64_t  disciplinedRawNs;  /* the last update from the source, with MXL_MEDIA_CLOCK_DISCIPLINED */
};
}
static_assert(sizeof(mxlMediaClockRecord) == 72, "must match mxl/mediaclock.h");

/*
 * Turns (CLOCK_MONOTONIC_RAW, PHC) samples into the record's linear mapping, keeping MXL time
 * continuous and monotonic: each update re-anchors at the current mapped time (no jump) with the
 * measured rate plus a correction that removes the phase error over `phase_time_constant_s`.
 * A phase error beyond `step_threshold_ns` (ptp4l stepped the PHC, or the first samples) re-anchors
 * on the sample itself - a visible jump, logged.
 */
class MediaClockServo {
public:
    struct Mapping { int64_t ref_raw; int64_t ref_media; double rate; };

    /* Feeds one sample; returns true once there is a mapping to publish. */
    bool feed(int64_t raw_ns, int64_t phc_ns);
    const Mapping& mapping() const { return m_; }
    int64_t last_phase_error_ns() const { return last_err_; }
    unsigned steps() const { return steps_; }

    double rate_window_s{8.0};
    double phase_time_constant_s{2.0};
    int64_t step_threshold_ns{1'000'000};

private:
    int64_t at(int64_t raw) const;
    std::deque<std::pair<int64_t, int64_t>> window_;
    Mapping m_{0, 0, 1.0};
    bool have_{false};
    int64_t last_err_{0};
    unsigned steps_{0};
};

/*
 * This host's boot id as the record's bootId: /proc/sys/kernel/random/boot_id, its first 16 hex
 * digits (8 bytes) in text order. False when unreadable (the record then carries none; readers use
 * the time test).
 */
bool host_boot_id(uint8_t out[8]);
/* A boot id from its UUID text form (32 hex digits, dashes skipped, trailing newline ignored): the first 8 bytes. */
bool parse_boot_id(const char* text, uint8_t out[8]);

class MediaClockPublisher {
public:
    explicit MediaClockPublisher(std::string path) : path_(std::move(path)) {}
    ~MediaClockPublisher();
    bool open();
    void publish(const MediaClockServo::Mapping& m, int64_t updated_raw, bool locked, uint64_t gmid);
    /* No sample from the source: once a second at most, the heartbeat (updatedRawNs = raw_now, HOLD
     * set, the mapping and the last discipline kept). Readers age the holdover from disciplinedRawNs. */
    void heartbeat(int64_t raw_now);
    /* The CLOCK_MONOTONIC_RAW of the last write (publish or heartbeat). */
    int64_t last_write_raw() const { return last_write_raw_; }
    /* heartbeat() clears LOCKED once the last discipline is older than this (tsmclk's TSMCLK_HOLD_S). */
    int64_t hold_ns{5'000'000'000LL};
    const std::string& path() const { return path_; }
    // Added to every refMediaNs: the PHC's numbering -> true TAI (mxl-stack PTP-HARDENING 6.2,
    // phcTaiCorrectionS). 0 while the PHC carries TAI numbering; set once at start.
    void set_tai_correction_ns(int64_t ns) { tai_correction_ns_ = ns; }

private:
    std::string path_;
    mxlMediaClockRecord* rec_{nullptr};
    uint8_t boot_id_[8]{};
    uint32_t boot_flag_{0};
    int64_t last_write_raw_{0};
    int64_t last_lock_write_raw_{0};
    int64_t tai_correction_ns_{0};
};
