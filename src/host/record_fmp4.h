// tiramisu/src/host/record_fmp4.h
// Minimal fragmented-MP4 (fMP4) writer for the live H.264 stream (issue #16,
// slice 1). PURE LOGIC: no Media Foundation, no D3D, no sockets, so the box
// structure is unit-testable offline (tests/test_record.cpp parses it back).
//
// Layout produced:
//   ftyp + moov (mvhd, trak/tkhd, mdia/mdhd+hdlr, minf/vmhd+dinf+stbl with
//   stsd/avc1/avcC and empty stts/stsc/stsz/stco, mvex/mehd+trex)
//   then one moof+mdat per fragment, each fragment starting on a keyframe or
//   closing after ~1 s of samples.
//
// The byte stream is what a browser <video> element fed through Media Source
// Extensions plays, and what an OBS browser source records.
#ifndef TIRAMISU_RECORD_FMP4_H
#define TIRAMISU_RECORD_FMP4_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace longan {

// Track configuration. timescale 10,000,000 matches the 100 ns capture clock,
// so fragment decode times are exact present timestamps with no rounding.
struct fmp4_config {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t timescale = 10000000;  // 100 ns units
  uint32_t bitrate_bps = 12000000;
  std::vector<uint8_t> sps;  // one NAL unit, NAL header included
  std::vector<uint8_t> pps;
};

// --- Annex B helpers (the MF H.264 encoder emits Annex B access units) -----

// Rewrite one Annex B access unit as an MP4 sample: every 00 00 01 / 00 00 00 01
// start code becomes a 4-byte big-endian NAL length. Returns false when the
// input carries no start code (nothing was written to *out).
bool fmp4_annexb_to_sample(const uint8_t* data, size_t len,
                           std::vector<uint8_t>* out);

// True when the access unit holds an IDR slice (NAL type 5): the sample can
// start a fragment. Pure NAL scan, never decodes anything.
bool fmp4_annexb_has_idr(const uint8_t* data, size_t len);

// Pull the first SPS (type 7) and PPS (type 8) NAL units out of an Annex B
// stream such as MF_MT_MPEG_SEQUENCE_HEADER. NAL headers are kept, so the
// vectors are exactly what avcC carries. Returns false when either is absent.
bool fmp4_annexb_split_ps(const uint8_t* data, size_t len,
                          std::vector<uint8_t>* sps,
                          std::vector<uint8_t>* pps);

class fmp4_writer {
 public:
  // Build ftyp + moov. Fails when the SPS/PPS or the frame size is missing:
  // an avcC without parameter sets is not a playable init segment.
  bool init(const fmp4_config& cfg);
  bool inited() const { return inited_; }

  // ftyp + moov, the bytes a client appends before any fragment.
  const std::string& init_segment() const { return init_; }

  // "avc1.640028" from the SPS profile/compat/level bytes, "" before init().
  // The MSE viewer page asks the host for this string before creating its
  // SourceBuffer, so it is derived from the real parameter sets, not assumed.
  std::string codec_string() const;

  uint32_t width() const { return cfg_.width; }
  uint32_t height() const { return cfg_.height; }
  uint32_t timescale() const { return cfg_.timescale; }

  // Buffer one encoded sample (already in MP4 form, see fmp4_annexb_to_sample).
  // dts is in the track timescale. Returns true and fills *fragment when this
  // sample closed a run: a keyframe arrived after buffered samples, or the
  // buffered run reached ~1 s. A non-keyframe submitted while nothing is
  // buffered is refused (a fragment may only start on a keyframe).
  bool add_sample(const uint8_t* sample, size_t len, uint64_t dts,
                  uint32_t duration, bool keyframe, std::string* fragment);

  // Close the buffered run whatever its length (recorder stop, final flush).
  bool flush(std::string* fragment);

  size_t pending_samples() const { return pending_data_.size(); }

 private:
  bool build_fragment(std::string* out);

  fmp4_config cfg_;
  std::string init_;
  std::vector<std::vector<uint8_t>> pending_data_;
  std::vector<uint64_t> pending_dts_;
  std::vector<uint32_t> pending_duration_;
  std::vector<bool> pending_key_;
  uint32_t sequence_ = 0;
  bool inited_ = false;
};

}  // namespace longan

#endif  // TIRAMISU_RECORD_FMP4_H
