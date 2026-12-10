// tiramisu/src/host/record_fmp4.cpp
// Minimal fragmented-MP4 writer + Annex B helpers (pure logic).
#include "record_fmp4.h"

#include <cstdio>
#include <cstring>

namespace longan {
namespace {

void put8(std::string& s, uint32_t v) {
  s.push_back(static_cast<char>(v & 0xFFu));
}
void put16(std::string& s, uint32_t v) {
  put8(s, v >> 8);
  put8(s, v);
}
void put24(std::string& s, uint32_t v) {
  put8(s, v >> 16);
  put8(s, v >> 8);
  put8(s, v);
}
void put32(std::string& s, uint32_t v) {
  put8(s, v >> 24);
  put8(s, v >> 16);
  put8(s, v >> 8);
  put8(s, v);
}
void put64(std::string& s, uint64_t v) {
  put32(s, static_cast<uint32_t>(v >> 32));
  put32(s, static_cast<uint32_t>(v));
}
void put_tag(std::string& s, const char* tag) { s.append(tag, 4); }

uint32_t read32(const std::string& s, size_t at) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(s[at])) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[at + 1])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[at + 2])) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(s[at + 3]));
}

// Offset of the first box of `type` in [begin, end), std::string::npos if any.
// Only the containers this writer emits are walked (moof > traf > ...).
size_t find_box(const std::string& s, size_t begin, size_t end,
                const char* type) {
  size_t p = begin;
  while (p + 8 <= end) {
    const uint32_t size = read32(s, p);
    if (size < 8 || p + size > end) break;
    if (std::memcmp(s.data() + p + 4, type, 4) == 0) return p;
    p += size;
  }
  return std::string::npos;
}

// MP4 box: 4-byte size (header included) + 4-byte type + body.
void box(std::string& out, const char* type, const std::string& body) {
  put32(out, static_cast<uint32_t>(8 + body.size()));
  put_tag(out, type);
  out += body;
}

// Full box: version byte + 24-bit flags precede the body.
void full_box(std::string& out, const char* type, uint8_t version,
              uint32_t flags, const std::string& body) {
  std::string b;
  put8(b, version);
  put24(b, flags & 0xFFFFFFu);
  b += body;
  box(out, type, b);
}

void put_matrix(std::string& s) {
  put32(s, 0x00010000u);  // a
  put32(s, 0);            // b
  put32(s, 0);            // u
  put32(s, 0);            // c
  put32(s, 0x00010000u);  // d
  put32(s, 0);            // v
  put32(s, 0);            // x
  put32(s, 0);            // y
  put32(s, 0x40000000u);  // w
}

// One NAL unit's extent inside an Annex B buffer.
struct nal {
  size_t offset;  // first byte after the start code
  size_t size;
};

// Collect the NAL units of an Annex B buffer. Returns the count, or 0 when the
// buffer does not begin with a start code (not Annex B at all).
//
// Both start-code lengths occur in the wild: the H.264 encoder emits
// 00 00 00 01 (a 4-byte code is a leading_zero_8bits followed by 00 00 01),
// and SPS/PPS blobs may carry either. A zero byte that belongs to the next
// start code is not part of the slice, so it is trimmed off the NAL's tail.
size_t split_nals(const uint8_t* data, size_t len, std::vector<nal>* out) {
  out->clear();
  // The first start code may be preceded by its leading zero byte.
  size_t first = len;
  for (size_t p = 0; p + 3 <= len && p < 4; ++p) {
    if (data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 1) {
      first = p;
      break;
    }
  }
  if (first == len) return 0;  // no start code: not Annex B
  size_t pos = first;
  while (pos + 3 <= len) {
    if (data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1) {
      const size_t start = pos + 3;
      size_t next = len;
      for (size_t p = start; p + 3 <= len; ++p) {
        if (data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 1) {
          next = p;
          break;
        }
      }
      size_t end = next;
      if (next < len && end > start && data[end - 1] == 0) --end;
      if (end > start) out->push_back({start, end - start});
      pos = next;
      continue;
    }
    ++pos;
  }
  return out->size();
}

}  // namespace

bool fmp4_annexb_to_sample(const uint8_t* data, size_t len,
                           std::vector<uint8_t>* out) {
  if (!data || !len || !out) return false;
  std::vector<nal> nals;
  if (split_nals(data, len, &nals) == 0) return false;
  out->clear();
  out->reserve(len + nals.size() * 2);
  for (const nal& n : nals) {
    const uint32_t size = static_cast<uint32_t>(n.size);
    out->push_back(static_cast<uint8_t>(size >> 24));
    out->push_back(static_cast<uint8_t>(size >> 16));
    out->push_back(static_cast<uint8_t>(size >> 8));
    out->push_back(static_cast<uint8_t>(size));
    out->insert(out->end(), data + n.offset, data + n.offset + n.size);
  }
  return !out->empty();
}

bool fmp4_annexb_has_idr(const uint8_t* data, size_t len) {
  if (!data || !len) return false;
  std::vector<nal> nals;
  if (split_nals(data, len, &nals) == 0) return false;
  for (const nal& n : nals) {
    // NAL header: forbidden_zero_bit | nal_ref_idc | nal_unit_type
    if ((data[n.offset] & 0x1Fu) == 5) return true;
  }
  return false;
}

bool fmp4_annexb_split_ps(const uint8_t* data, size_t len,
                          std::vector<uint8_t>* sps,
                          std::vector<uint8_t>* pps) {
  if (!data || !len || !sps || !pps) return false;
  std::vector<nal> nals;
  if (split_nals(data, len, &nals) == 0) return false;
  bool have_sps = false, have_pps = false;
  for (const nal& n : nals) {
    const uint8_t type = data[n.offset] & 0x1Fu;
    if (type == 7 && !have_sps) {
      sps->assign(data + n.offset, data + n.offset + n.size);
      have_sps = true;
    } else if (type == 8 && !have_pps) {
      pps->assign(data + n.offset, data + n.offset + n.size);
      have_pps = true;
    }
  }
  return have_sps && have_pps;
}

bool fmp4_writer::init(const fmp4_config& cfg) {
  inited_ = false;
  init_.clear();
  cfg_ = cfg;
  if (!cfg.width || !cfg.height) return false;
  if (!cfg.timescale) cfg_.timescale = 10000000;
  if (cfg.sps.size() < 4 || cfg.sps.size() > 255) return false;
  if (cfg.pps.empty() || cfg.pps.size() > 255) return false;

  std::string ftyp;
  put_tag(ftyp, "isom");
  put32(ftyp, 512);      // minor version
  put_tag(ftyp, "isom");  // compatible brands: iso base, iso6 (fragmented),
  put_tag(ftyp, "iso6");  // avc1, mp41 -- the set browsers accept
  put_tag(ftyp, "avc1");
  put_tag(ftyp, "mp41");
  std::string out;
  box(out, "ftyp", ftyp);

  std::string moov;

  std::string mvhd;
  put32(mvhd, 0);                 // creation_time
  put32(mvhd, 0);                 // modification_time
  put32(mvhd, cfg_.timescale);    // timescale
  put32(mvhd, 0);                 // duration (fragmented: unknown)
  put32(mvhd, 0x00010000u);       // rate 1.0
  put16(mvhd, 0x0100);            // volume 1.0
  put16(mvhd, 0);                 // reserved
  put32(mvhd, 0);                 // reserved
  put32(mvhd, 0);                 // reserved
  put_matrix(mvhd);
  for (int i = 0; i < 6; ++i) put32(mvhd, 0);  // pre_defined
  put32(mvhd, 2);                 // next_track_ID
  full_box(moov, "mvhd", 0, 0, mvhd);

  std::string tkhd;
  put32(tkhd, 0);                 // creation_time
  put32(tkhd, 0);                 // modification_time
  put32(tkhd, 1);                 // track_ID
  put32(tkhd, 0);                 // reserved
  put32(tkhd, 0);                 // duration
  put32(tkhd, 0);                 // reserved
  put32(tkhd, 0);                 // reserved
  put16(tkhd, 0);                 // layer
  put16(tkhd, 0);                 // alternate_group
  put16(tkhd, 0);                 // volume (video: 0)
  put16(tkhd, 0);                 // reserved
  put_matrix(tkhd);
  put32(tkhd, cfg_.width << 16);  // width, 16.16 fixed point
  put32(tkhd, cfg_.height << 16);

  std::string mdhd;
  put32(mdhd, 0);                 // creation_time
  put32(mdhd, 0);                 // modification_time
  put32(mdhd, cfg_.timescale);
  put32(mdhd, 0);                 // duration
  put16(mdhd, 0x55C4);            // language 'und'
  put16(mdhd, 0);                 // pre_defined

  std::string hdlr;
  put32(hdlr, 0);                 // pre_defined
  put_tag(hdlr, "vide");          // handler_type
  put32(hdlr, 0);                 // reserved
  put32(hdlr, 0);
  put32(hdlr, 0);
  hdlr.append("VideoHandler", 12);
  put8(hdlr, 0);                  // name, NUL terminated

  std::string vmhd;
  put16(vmhd, 0);                 // graphicsmode: copy
  put16(vmhd, 0);                 // opcolor r
  put16(vmhd, 0);                 // opcolor g
  put16(vmhd, 0);                 // opcolor b

  std::string dref;
  put32(dref, 1);                 // entry_count
  full_box(dref, "url ", 0, 1, std::string());  // self-contained

  // avc1 sample entry
  std::string avc1;
  for (int i = 0; i < 6; ++i) put8(avc1, 0);  // reserved
  put16(avc1, 1);                             // data_reference_index
  put16(avc1, 0);                             // pre_defined
  put16(avc1, 0);                             // reserved
  for (int i = 0; i < 3; ++i) put32(avc1, 0);  // pre_defined
  put16(avc1, cfg_.width);
  put16(avc1, cfg_.height);
  put32(avc1, 0x00480000u);  // horizresolution 72 dpi
  put32(avc1, 0x00480000u);  // vertresolution 72 dpi
  put32(avc1, 0);            // reserved
  put16(avc1, 1);            // frame_count
  for (int i = 0; i < 8; ++i) put8(avc1, 0);  // compressorname (32 bytes)
  for (int i = 8; i < 32; ++i) put8(avc1, 0);
  put16(avc1, 0x0018);       // depth
  put16(avc1, 0xFFFF);       // pre_defined = -1

  std::string avcc;
  put8(avcc, 1);             // configurationVersion
  put8(avcc, cfg_.sps[1]);   // AVCProfileIndication
  put8(avcc, cfg_.sps[2]);   // profile_compatibility
  put8(avcc, cfg_.sps[3]);   // AVCLevelIndication
  put8(avcc, 0xFC | 3);      // lengthSizeMinusOne: 4-byte NAL lengths
  put8(avcc, 0xE0 | 1);      // numOfSequenceParameterSets
  put16(avcc, static_cast<uint32_t>(cfg_.sps.size()));
  avcc.append(reinterpret_cast<const char*>(cfg_.sps.data()), cfg_.sps.size());
  put8(avcc, 1);             // numOfPictureParameterSets
  put16(avcc, static_cast<uint32_t>(cfg_.pps.size()));
  avcc.append(reinterpret_cast<const char*>(cfg_.pps.data()), cfg_.pps.size());
  box(avc1, "avcC", avcc);

  std::string stsd;
  put32(stsd, 1);            // entry_count
  box(stsd, "avc1", avc1);

  std::string empty_table;
  put32(empty_table, 0);     // entry_count

  std::string stsz;
  put32(stsz, 0);            // sample_size (0 = per-sample sizes in trun)
  put32(stsz, 0);            // sample_count (fragmented: empty)

  std::string stbl;
  full_box(stbl, "stsd", 0, 0, stsd);
  full_box(stbl, "stts", 0, 0, empty_table);
  full_box(stbl, "stsc", 0, 0, empty_table);
  full_box(stbl, "stsz", 0, 0, stsz);
  full_box(stbl, "stco", 0, 0, empty_table);

  std::string dinf;
  full_box(dinf, "dref", 0, 0, dref);

  std::string minf;
  full_box(minf, "vmhd", 0, 1, vmhd);
  box(minf, "dinf", dinf);
  box(minf, "stbl", stbl);

  std::string mdia;
  full_box(mdia, "mdhd", 0, 0, mdhd);
  full_box(mdia, "hdlr", 0, 0, hdlr);
  box(mdia, "minf", minf);

  std::string trak;
  full_box(trak, "tkhd", 0, 3, tkhd);  // flags 3: enabled + in movie
  box(trak, "mdia", mdia);
  box(moov, "trak", trak);

  // Movie extends box: without mvex+trex a parser treats the file as a plain
  // MP4 and ignores every moof, so this is required for fragmented playback.
  std::string mehd;
  put32(mehd, 0);            // fragment_duration (unknown)
  std::string trex;
  put32(trex, 1);            // track_ID
  put32(trex, 1);            // default_sample_description_index
  put32(trex, 0);            // default_sample_duration
  put32(trex, 0);            // default_sample_size
  put32(trex, 0);            // default_sample_flags
  std::string mvex;
  full_box(mvex, "mehd", 0, 0, mehd);
  full_box(mvex, "trex", 0, 0, trex);
  box(moov, "mvex", mvex);

  box(out, "moov", moov);

  init_ = std::move(out);
  inited_ = true;
  return true;
}

std::string fmp4_writer::codec_string() const {
  if (!inited_ || cfg_.sps.size() < 4) return std::string();
  char buf[32];
  snprintf(buf, sizeof(buf), "avc1.%02x%02x%02x", cfg_.sps[1], cfg_.sps[2],
           cfg_.sps[3]);
  return std::string(buf);
}

bool fmp4_writer::add_sample(const uint8_t* sample, size_t len, uint64_t dts,
                             uint32_t duration, bool keyframe,
                             std::string* fragment) {
  if (!inited_ || !sample || !len) return false;
  if (fragment) fragment->clear();
  if (pending_data_.empty() && !keyframe) return false;  // no keyframe to start

  std::string closed;
  if (keyframe && !pending_data_.empty()) {
    std::string prev;
    if (flush(&prev)) closed += prev;
  }

  pending_data_.emplace_back(sample, sample + len);
  pending_dts_.push_back(dts);
  pending_duration_.push_back(duration ? duration : 1);
  pending_key_.push_back(keyframe);

  // ~1 s fragments keep the latency and the buffered range manageable even
  // when the encoder's keyframe interval is longer.
  uint64_t span = 0;
  for (size_t i = 0; i < pending_duration_.size(); ++i) span += pending_duration_[i];
  if (span >= cfg_.timescale) {
    std::string next;
    if (flush(&next)) closed += next;
  }
  if (closed.empty()) return false;
  if (fragment) *fragment = std::move(closed);
  return true;
}

bool fmp4_writer::flush(std::string* fragment) {
  if (!inited_ || pending_data_.empty()) return false;
  std::string out;
  if (!build_fragment(&out)) return false;
  pending_data_.clear();
  pending_dts_.clear();
  pending_duration_.clear();
  pending_key_.clear();
  if (fragment) *fragment = std::move(out);
  return true;
}

bool fmp4_writer::build_fragment(std::string* out) {
  if (pending_data_.empty()) return false;

  std::string traf;

  std::string tfhd;
  put32(tfhd, 1);  // track_ID
  full_box(traf, "tfhd", 0, 0x020000, tfhd);  // default-base-is-moof

  std::string tfdt;
  put64(tfdt, pending_dts_.front());          // baseMediaDecodeTime
  full_box(traf, "tfdt", 1, 0, tfdt);         // version 1: 64-bit

  // trun: data-offset + per-sample duration/size/flags
  std::string trun;
  put32(trun, static_cast<uint32_t>(pending_data_.size()));
  put32(trun, 0);  // data_offset: patched once the moof size is known
  for (size_t i = 0; i < pending_data_.size(); ++i) {
    put32(trun, pending_duration_[i]);
    put32(trun, static_cast<uint32_t>(pending_data_[i].size()));
    // sample_flags: bit 16 is_sample_depended_on... layout is
    //   reserved(4) is_leading(2) sample_depends_on(2) is_depended_on(2)
    //   has_redundancy(2) sample_padding(3) is_non_sync(1) ... in the high 16.
    // Keyframe: depends_on=2 (I), sync. Others: depends_on=1, non-sync.
    put32(trun, pending_key_[i] ? 0x02000000u : 0x01010000u);
  }
  full_box(traf, "trun", 0, 0x000701, trun);

  std::string mfhd;
  put32(mfhd, ++sequence_);
  std::string moof_body;
  full_box(moof_body, "mfhd", 0, 0, mfhd);
  box(moof_body, "traf", traf);

  std::string moof;
  box(moof, "moof", moof_body);

  // data_offset = first sample byte relative to the start of the moof box:
  // the mdat header follows the moof, then the payload.
  const size_t payload_at = moof.size() + 8;
  // Walk the boxes we just emitted instead of trusting an offset calculation:
  // the trun's data_offset is the 4 bytes after version/flags + sample_count.
  const size_t traf_at = find_box(moof, 8, moof.size(), "traf");
  if (traf_at == std::string::npos) return false;
  const uint32_t traf_size = read32(moof, traf_at);
  const size_t trun_at =
      find_box(moof, traf_at + 8, traf_at + traf_size, "trun");
  if (trun_at == std::string::npos) return false;
  const size_t data_offset_at = trun_at + 8 + 4 + 4;
  if (data_offset_at + 4 > moof.size()) return false;
  const uint32_t data_offset = static_cast<uint32_t>(payload_at);
  moof[data_offset_at + 0] = static_cast<char>((data_offset >> 24) & 0xFF);
  moof[data_offset_at + 1] = static_cast<char>((data_offset >> 16) & 0xFF);
  moof[data_offset_at + 2] = static_cast<char>((data_offset >> 8) & 0xFF);
  moof[data_offset_at + 3] = static_cast<char>(data_offset & 0xFF);

  std::string payload;
  size_t total = 0;
  for (const auto& sample : pending_data_) total += sample.size();
  payload.reserve(total);
  for (const auto& sample : pending_data_)
    payload.append(reinterpret_cast<const char*>(sample.data()), sample.size());

  std::string mdat;
  put32(mdat, static_cast<uint32_t>(8 + payload.size()));
  put_tag(mdat, "mdat");
  mdat += payload;

  std::string frag = std::move(moof);
  frag += mdat;
  if (out) *out = std::move(frag);
  return true;
}

}  // namespace longan
