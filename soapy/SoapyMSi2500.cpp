// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * SoapySDR module for libmsi2500: lets SDR++, GQRX, CubicSDR, GNU Radio and
 * anything else that speaks SoapySDR use MSi2500/MSi001 receivers through
 * this driver. Driver key: "msi2500". Device args: "path=<usb path>" or
 * "index=<n>" (see msi_rx -l).
 */
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.hpp>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Logger.hpp>
#include <SoapySDR/Registry.hpp>
#include <SoapySDR/Modules.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
#include "msi2500.h"
}

namespace {

/* Single-producer ring of complex int16 samples, filled by the driver's USB
 * thread and drained by readStream(). On overflow the oldest data is
 * dropped and the next read reports SOAPY_SDR_OVERFLOW. */
class SampleRing {
public:
    explicit SampleRing(size_t pairs) : buf_(2 * pairs), cap_(pairs) {}

    void reset() { std::lock_guard<std::mutex> l(m_); head_ = tail_ = 0; overflow_ = false; }

    void push(const int16_t *iq, size_t n)
    {
        {
            std::lock_guard<std::mutex> l(m_);
            if (n > cap_) { iq += 2 * (n - cap_); n = cap_; }
            size_t used = head_ - tail_;
            if (used + n > cap_) { tail_ += used + n - cap_; overflow_ = true; }
            for (size_t k = 0; k < n; k++) {
                size_t at = (head_ + k) % cap_;
                buf_[2 * at] = iq[2 * k];
                buf_[2 * at + 1] = iq[2 * k + 1];
            }
            head_ += n;
        }
        cv_.notify_one();
    }

    /* Wait up to timeout for data; copy up to n pairs. Returns pairs copied,
     * 0 on timeout, or -1 if an overflow happened since the last read. */
    long pop(int16_t *out, size_t n, long timeoutUs)
    {
        std::unique_lock<std::mutex> l(m_);
        if (!cv_.wait_for(l, std::chrono::microseconds(timeoutUs), [&] { return head_ != tail_ || overflow_; }))
            return 0;
        if (overflow_) { overflow_ = false; return -1; }
        size_t take = std::min(n, (size_t)(head_ - tail_));
        for (size_t k = 0; k < take; k++) {
            size_t at = (tail_ + k) % cap_;
            out[2 * k] = buf_[2 * at];
            out[2 * k + 1] = buf_[2 * at + 1];
        }
        tail_ += take;
        return (long)take;
    }

private:
    std::vector<int16_t> buf_;
    size_t cap_;
    unsigned long long head_ = 0, tail_ = 0;
    bool overflow_ = false;
    std::mutex m_;
    std::condition_variable cv_;
};

std::string errText(int r) { return std::string("msi2500: ") + msi_strerror(r); }
void check(int r) { if (r < 0) throw std::runtime_error(errText(r)); }

class MSi2500Device : public SoapySDR::Device {
public:
    explicit MSi2500Device(const SoapySDR::Kwargs &args) : ring_(1 << 22)
    {
        int r;
        if (args.count("path")) r = msi_open_path(&dev_, args.at("path").c_str());
        else r = msi_open(&dev_, args.count("index") ? (unsigned)std::stoul(args.at("index")) : 0u);
        check(r);
        msi_set_sample_rate(dev_, 2400000);
        msi_set_iq_correction(dev_, 1);
        msi_device_info_t info;
        if (msi_get_device_info(dev_, &info) == MSI_OK) path_ = info.path;
    }

    ~MSi2500Device() override { msi_close(dev_); }

    /* ---- identity ---- */
    std::string getDriverKey() const override { return "msi2500"; }
    std::string getHardwareKey() const override { return "MSi2500/MSi001"; }
    SoapySDR::Kwargs getHardwareInfo() const override
    {
        return { { "library", msi_version() }, { "path", path_ } };
    }
    size_t getNumChannels(const int dir) const override { return dir == SOAPY_SDR_RX ? 1 : 0; }

    /* ---- stream ---- */
    std::vector<std::string> getStreamFormats(const int, const size_t) const override
    {
        return { SOAPY_SDR_CS16, SOAPY_SDR_CF32 };
    }
    std::string getNativeStreamFormat(const int, const size_t, double &fullScale) const override
    {
        fullScale = 32768;
        return SOAPY_SDR_CS16;
    }

    SoapySDR::Stream *setupStream(const int dir, const std::string &format,
                                  const std::vector<size_t> &channels, const SoapySDR::Kwargs &) override
    {
        if (dir != SOAPY_SDR_RX) throw std::runtime_error("msi2500: receive only");
        if (channels.size() > 1 || (channels.size() == 1 && channels[0] != 0))
            throw std::runtime_error("msi2500: one channel only");
        if (format == SOAPY_SDR_CS16) cf32_ = false;
        else if (format == SOAPY_SDR_CF32) cf32_ = true;
        else throw std::runtime_error("msi2500: format must be CS16 or CF32");
        return reinterpret_cast<SoapySDR::Stream *>(this);
    }
    void closeStream(SoapySDR::Stream *) override { stop(); }
    size_t getStreamMTU(SoapySDR::Stream *) const override { return 16384; }

    int activateStream(SoapySDR::Stream *, const int flags, const long long, const size_t) override
    {
        if (flags != 0) return SOAPY_SDR_NOT_SUPPORTED;
        return start();
    }
    int deactivateStream(SoapySDR::Stream *, const int, const long long) override
    {
        stop();
        return 0;
    }

    int readStream(SoapySDR::Stream *, void *const *buffs, const size_t numElems, int &flags,
                   long long &timeNs, const long timeoutUs) override
    {
        flags = 0;
        timeNs = 0;
        if (msi_get_state(dev_) == MSI_STATE_DISCONNECTED) return SOAPY_SDR_NOT_SUPPORTED;
        size_t n = std::min(numElems, getStreamMTU(nullptr));
        if (scratch_.size() < 2 * n) scratch_.resize(2 * n);
        int16_t *dst = cf32_ ? scratch_.data() : static_cast<int16_t *>(buffs[0]);
        long got = ring_.pop(dst, n, timeoutUs);
        if (got < 0) return SOAPY_SDR_OVERFLOW;
        if (got == 0) return SOAPY_SDR_TIMEOUT;
        if (cf32_) {
            float *f = static_cast<float *>(buffs[0]);
            for (long k = 0; k < 2 * got; k++) f[k] = dst[k] * (1.0f / 32768.0f);
        }
        return (int)got;
    }

    /* ---- antenna ---- */
    std::vector<std::string> listAntennas(const int, const size_t) const override { return { "RX" }; }
    void setAntenna(const int, const size_t, const std::string &) override {}
    std::string getAntenna(const int, const size_t) const override { return "RX"; }

    /* ---- corrections ---- */
    bool hasDCOffsetMode(const int, const size_t) const override { return true; }
    void setDCOffsetMode(const int, const size_t, const bool automatic) override
    {
        msi_set_iq_correction(dev_, automatic ? 1 : 0);   /* removes DC and IQ imbalance together */
    }
    bool getDCOffsetMode(const int, const size_t) const override { return msi_get_iq_correction(dev_) != 0; }

    bool hasFrequencyCorrection(const int, const size_t) const override { return true; }
    void setFrequencyCorrection(const int, const size_t, const double ppm) override
    {
        check(msi_set_ppm(dev_, ppm));
        restartIfStreaming();   /* the sample clock picks up the correction at stream start */
    }
    double getFrequencyCorrection(const int, const size_t) const override { return msi_get_ppm(dev_); }

    /* ---- gain ---- */
    std::vector<std::string> listGains(const int, const size_t) const override { return { "TUNER" }; }
    bool hasGainMode(const int, const size_t) const override { return true; }
    void setGainMode(const int, const size_t, const bool automatic) override
    {
        if (automatic) check(msi_set_agc(dev_, 1, -30));
        else check(msi_set_gain(dev_, msi_get_gain(dev_)));   /* manual, holding the current gain */
    }
    bool getGainMode(const int, const size_t) const override { return msi_get_agc(dev_) != 0; }
    void setGain(const int, const size_t, const double value) override { check(msi_set_gain(dev_, (int)(value + 0.5))); }
    void setGain(const int dir, const size_t ch, const std::string &, const double value) override { setGain(dir, ch, value); }
    double getGain(const int, const size_t) const override { return msi_get_gain(dev_); }
    double getGain(const int, const size_t, const std::string &) const override { return msi_get_gain(dev_); }
    SoapySDR::Range getGainRange(const int, const size_t) const override { return SoapySDR::Range(0, 102, 1); }
    SoapySDR::Range getGainRange(const int, const size_t, const std::string &) const override { return SoapySDR::Range(0, 102, 1); }

    /* ---- frequency ---- */
    void setFrequency(const int, const size_t, const double f, const SoapySDR::Kwargs &) override
    {
        int r = msi_set_frequency(dev_, (uint64_t)(f + 0.5));
        if (r == MSI_ERR_UNSUPPORTED)
            SoapySDR::logf(SOAPY_SDR_WARNING, "msi2500: %.3f MHz is in the tuner's 250-420 MHz gap", f / 1e6);
        else check(r);
    }
    void setFrequency(const int dir, const size_t ch, const std::string &name, const double f,
                      const SoapySDR::Kwargs &args) override
    {
        if (name != "RF") throw std::runtime_error("msi2500: only the RF element can be tuned");
        setFrequency(dir, ch, f, args);
    }
    double getFrequency(const int, const size_t) const override { return msi_get_actual_frequency(dev_); }
    double getFrequency(const int, const size_t, const std::string &) const override { return msi_get_actual_frequency(dev_); }
    std::vector<std::string> listFrequencies(const int, const size_t) const override { return { "RF" }; }
    SoapySDR::RangeList getFrequencyRange(const int, const size_t) const override
    {
        return { SoapySDR::Range(100e3, 250e6), SoapySDR::Range(420e6, 2000e6) };
    }
    SoapySDR::RangeList getFrequencyRange(const int dir, const size_t ch, const std::string &) const override
    {
        return getFrequencyRange(dir, ch);
    }

    /* ---- sample rate and bandwidth ---- */
    void setSampleRate(const int, const size_t, const double rate) override
    {
        bool was = streaming_;
        if (was) stop();
        check(msi_set_sample_rate(dev_, (uint32_t)(rate + 0.5)));
        if (was) start();
    }
    double getSampleRate(const int, const size_t) const override { return msi_get_sample_rate(dev_); }
    std::vector<double> listSampleRates(const int, const size_t) const override
    {
        /* multiples of 2.048 MS/s are left out: they carry a built-in tone pair */
        return { 2.4e6, 3.0e6, 4.8e6, 5.76e6, 6.0e6, 7.68e6, 8.0e6, 9.0e6, 10.0e6, 12.0e6 };
    }
    SoapySDR::RangeList getSampleRateRange(const int, const size_t) const override
    {
        return { SoapySDR::Range(1.3e6, 12.096e6) };
    }
    void setBandwidth(const int, const size_t, const double bw) override { check(msi_set_bandwidth(dev_, (uint32_t)bw)); }
    double getBandwidth(const int, const size_t) const override { return msi_get_bandwidth(dev_); }
    std::vector<double> listBandwidths(const int, const size_t) const override
    {
        uint32_t bw[8];
        int n = msi_list_bandwidths(bw, 8);
        return std::vector<double>(bw, bw + (n < 8 ? n : 8));
    }

private:
    static void onSamples(const int16_t *iq, size_t n, void *ctx)
    {
        static_cast<MSi2500Device *>(ctx)->ring_.push(iq, n);
    }

    int start()
    {
        if (streaming_) return 0;
        ring_.reset();
        int r = msi_start_rx(dev_, onSamples, this);
        if (r < 0) { SoapySDR::log(SOAPY_SDR_ERROR, errText(r)); return SOAPY_SDR_STREAM_ERROR; }
        streaming_ = true;
        return 0;
    }
    void stop()
    {
        if (!streaming_) return;
        msi_stop_rx(dev_);
        streaming_ = false;
    }
    void restartIfStreaming() { if (streaming_) { stop(); start(); } }

    msi_dev *dev_ = nullptr;
    std::string path_;
    SampleRing ring_;
    std::vector<int16_t> scratch_;
    bool cf32_ = false;
    bool streaming_ = false;
};

SoapySDR::KwargsList findMSi2500(const SoapySDR::Kwargs &args)
{
    SoapySDR::KwargsList out;
    msi_device_info_t list[16];
    int n = msi_list_devices(list, 16);
    for (int i = 0; i < n && i < 16; i++) {
        if (args.count("path") && args.at("path") != list[i].path) continue;
        if (args.count("index") && std::stoul(args.at("index")) != (unsigned long)i) continue;
        SoapySDR::Kwargs k;
        k["driver"] = "msi2500";
        k["label"] = std::string("MSi2500 SDR :: ") + list[i].path;
        k["path"] = list[i].path;
        k["index"] = std::to_string(i);
        out.push_back(k);
    }
    return out;
}

SoapySDR::Device *makeMSi2500(const SoapySDR::Kwargs &args) { return new MSi2500Device(args); }

SoapySDR::Registry registerMSi2500("msi2500", &findMSi2500, &makeMSi2500, SOAPY_SDR_ABI_VERSION);

/* shown by SoapySDRUtil --info next to the module path */
SoapySDR::ModuleVersion moduleVersion(MSI2500_VERSION);

} // namespace
