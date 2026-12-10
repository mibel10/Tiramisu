// tiramisu/tests/test_record.cpp
// Offline gate for issue #16 slice 1 (live video streaming, video only).
//
// What CANNOT run on Linux and is therefore NOT faked here: the Media
// Foundation H.264 encoder (record_encoder.cpp) and the D3D11 capture that
// feeds it. They are Windows/UWP-only and are covered by the live console
// check that follows this gate. What this file proves, with the real code:
//   * the fMP4 writer emits a well-formed ftyp+moov whose avcC carries the
//     encoder's own SPS/PPS, and one moof+mdat per fragment whose trun says
//     where the bytes are, whose first sample is a keyframe, and whose tfdt
//     increases between fragments;
//   * the Annex B helpers turn real NAL units into MP4 samples and back;
//   * streaming settings are off by default, clamp in the ini, and apply
//     from the dashboard JSON while unknown keys are ignored;
//   * the recorder state machine starts/stop/fails, drops a frame submitted
//     while off, cuts a slow client instead of blocking, and hands a client
//     that connected before the encoder started its init segment first.
#include "../src/host/record_core.h"
#include "../src/host/record_fmp4.h"
#include "../src/host/settings.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg)                                    \
  do {                                                      \
    if (cond) {                                             \
      ++g_pass;                                             \
      printf("  ok: %s\n", (msg));                          \
    } else {                                                \
      ++g_fail;                                             \
      printf("  FAIL: %s (line %d)\n", (msg), __LINE__);    \
    }                                                       \
  } while (0)

using longan::fmp4_annexb_has_idr;
using longan::fmp4_annexb_split_ps;
using longan::fmp4_annexb_to_sample;
using longan::fmp4_config;
using longan::fmp4_writer;
using longan::host_settings;
using longan::record_core;

// A real 1080p High-profile SPS/PPS pair (NAL headers included) to stand in
// for what the MF encoder hands the muxer.
static const uint8_t k_sps[] = {
    0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, 0x78, 0x02, 0x27, 0xe5,
    0x84, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xf0,
    0x3c, 0x60, 0xc6, 0x58};
static const uint8_t k_pps[] = {0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0};

static std::vector<uint8_t> annexb(std::initializer_list<uint8_t> nal) {
  std::vector<uint8_t> out = {0x00, 0x00, 0x00, 0x01};
  out.insert(out.end(), nal.begin(), nal.end());
  return out;
}

static std::vector<uint8_t> cat(const std::vector<uint8_t>& a,
                                const std::vector<uint8_t>& b) {
  std::vector<uint8_t> out = a;
  out.insert(out.end(), b.begin(), b.end());
  return out;
}

static uint32_t be32(const std::string& s, size_t at) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(s[at])) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[at + 1])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(s[at + 2])) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(s[at + 3]));
}

static uint64_t be64(const std::string& s, size_t at) {
  return (static_cast<uint64_t>(be32(s, at)) << 32) | be32(s, at + 4);
}

struct box_span {
  std::string type;
  size_t at;
  size_t size;
};

// Walk one level of MP4 boxes. Returns false when a size runs past the region
// or the boxes do not exactly fill it -- either would be a malformed file.
static bool walk(const std::string& s, size_t begin, size_t end,
                 std::vector<box_span>* out) {
  size_t p = begin;
  while (p + 8 <= end) {
    const uint32_t size = be32(s, p);
    if (size < 8 || p + size > end) return false;
    box_span b{s.substr(p + 4, 4), p, size};
    out->push_back(b);
    p += size;
  }
  return p == end;
}

static const box_span* find(const std::vector<box_span>& boxes,
                            const char* type) {
  for (const auto& b : boxes)
    if (b.type == type) return &b;
  return nullptr;
}

static bool bytes_equal(const uint8_t* a, size_t n, const uint8_t* b,
                        size_t m) {
  return n == m && (n == 0 || std::equal(a, a + n, b));
}

// ---- fMP4 ----------------------------------------------------------------

static void test_annexb_helpers() {
  printf("annexb helpers\n");
  const std::vector<uint8_t> stream = cat(annexb({0x67, 0x64, 0x00, 0x28,
                                                  0xac, 0xd9, 0x40}),
                                          annexb({0x68, 0xeb, 0xe3, 0xcb}));
  std::vector<uint8_t> sps, pps;
  CHECK(fmp4_annexb_split_ps(stream.data(), stream.size(), &sps, &pps),
        "split_ps finds both parameter sets");
  CHECK(bytes_equal(sps.data(), sps.size(), stream.data() + 4, 7),
        "split_ps keeps the SPS NAL header and payload");
  CHECK(bytes_equal(pps.data(), pps.size(), stream.data() + stream.size() - 4,
                    4),
        "split_ps keeps the PPS NAL header and payload");

  // IDR (type 5) versus a non-IDR slice (type 1).
  const auto idr = annexb({0x65, 0x88, 0x84, 0x00});
  const auto slice = annexb({0x41, 0x9a, 0x02, 0x0a});
  CHECK(fmp4_annexb_has_idr(idr.data(), idr.size()), "type 5 is an IDR");
  CHECK(!fmp4_annexb_has_idr(slice.data(), slice.size()),
        "type 1 is not an IDR");

  // Access unit -> MP4 sample: 4-byte NAL lengths instead of start codes.
  const std::vector<uint8_t> au = cat(annexb({0x65, 1, 2, 3}),
                                      annexb({0x41, 4, 5}));
  std::vector<uint8_t> sample;
  CHECK(fmp4_annexb_to_sample(au.data(), au.size(), &sample),
        "converts an Annex B access unit to an MP4 sample");
  CHECK(sample.size() == au.size(),
        "each 4-byte start code becomes a 4-byte NAL length");
  CHECK(be32(std::string(sample.begin(), sample.end()), 0) == 4,
        "first NAL length is 4");
  CHECK(be32(std::string(sample.begin(), sample.end()), 8) == 3,
        "second NAL length is 3");

  std::vector<uint8_t> none;
  CHECK(!fmp4_annexb_to_sample(k_sps, 0, &none),
        "an empty buffer is refused");
  const uint8_t junk[] = {8, 9, 10, 11, 12};
  CHECK(!fmp4_annexb_to_sample(junk, sizeof(junk), &none),
        "a buffer without a start code is refused");
}

static void test_init_segment() {
  printf("fMP4 init segment\n");
  fmp4_config cfg;
  cfg.width = 1920;
  cfg.height = 1080;
  cfg.bitrate_bps = 12000000;
  cfg.sps.assign(k_sps, k_sps + sizeof(k_sps));
  cfg.pps.assign(k_pps, k_pps + sizeof(k_pps));

  fmp4_writer w;
  CHECK(w.init(cfg), "init builds ftyp+moov");
  const std::string& init = w.init_segment();
  CHECK(!init.empty(), "init segment is not empty");
  CHECK(w.codec_string() == "avc1.640028",
        "codec string comes from the SPS profile/level bytes");

  std::vector<box_span> top;
  CHECK(walk(init, 0, init.size(), &top), "top level boxes are well formed");
  CHECK(top.size() == 2, "exactly two top level boxes");
  CHECK(top.size() == 2 && top[0].type == "ftyp", "first box is ftyp");
  CHECK(top.size() == 2 && top[1].type == "moov", "second box is moov");
  size_t sum = 0;
  for (const auto& b : top) sum += b.size;
  CHECK(sum == init.size(), "box sizes add up to the init segment length");

  // moov -> mvex/trex (fragmented file) and trak/mdia/minf/stbl/stsd/avc1.
  std::vector<box_span> moov;
  CHECK(walk(init, top[1].at + 8, top[1].at + top[1].size, &moov),
        "moov children are well formed");
  CHECK(find(moov, "mvex") != nullptr, "moov carries mvex (fragmented file)");
  const box_span* trak = find(moov, "trak");
  CHECK(trak != nullptr, "moov carries a track");

  // Walk down to stsd -> avc1 and check the avcC payload byte by byte.
  std::vector<box_span> mdia, minf, stbl, stsd, avc1;
  bool path_ok = trak != nullptr;
  const box_span* mdia_b = nullptr;
  if (path_ok) {
    path_ok = walk(init, trak->at + 8, trak->at + trak->size, &mdia) &&
              (mdia_b = find(mdia, "mdia")) != nullptr;
  }
  const box_span* minf_b = nullptr;
  if (path_ok) {
    path_ok = walk(init, mdia_b->at + 8, mdia_b->at + mdia_b->size, &minf) &&
              (minf_b = find(minf, "minf")) != nullptr;
  }
  const box_span* stbl_b = nullptr;
  if (path_ok) {
    path_ok = walk(init, minf_b->at + 8, minf_b->at + minf_b->size, &stbl) &&
              (stbl_b = find(stbl, "stbl")) != nullptr;
  }
  const box_span* stsd_b = nullptr;
  if (path_ok) {
    path_ok = walk(init, stbl_b->at + 8, stbl_b->at + stbl_b->size, &stsd) &&
              (stsd_b = find(stsd, "stsd")) != nullptr;
  }
  CHECK(path_ok, "trak/mdia/minf/stbl/stsd chain is well formed");
  if (path_ok) {
    // stsd is a FullBox (4) + entry_count (4) before its entries.
    path_ok = walk(init, stsd_b->at + 16, stsd_b->at + stsd_b->size, &avc1);
    CHECK(path_ok && find(avc1, "avc1") != nullptr,
          "stsd carries one avc1 sample entry");
  }

  // Locate avcC inside the avc1 sample entry and verify its contents.
  const uint8_t* init_bytes = reinterpret_cast<const uint8_t*>(init.data());
  size_t avcc_at = std::string::npos;
  for (size_t i = 4; i + 4 <= init.size(); ++i) {
    if (init.compare(i, 4, "avcC") == 0) {
      const uint32_t box_size = be32(init, i - 4);
      if (box_size >= 15 && i - 4 + box_size <= init.size()) {
        avcc_at = i - 4;
        break;
      }
    }
  }
  CHECK(avcc_at != std::string::npos, "avcC box is present");
  if (avcc_at != std::string::npos) {
    const size_t body = avcc_at + 8;
    CHECK(static_cast<uint8_t>(init[body]) == 1, "avcC version is 1");
    CHECK(static_cast<uint8_t>(init[body + 1]) == k_sps[1],
          "avcC profile matches the SPS");
    CHECK(static_cast<uint8_t>(init[body + 2]) == k_sps[2],
          "avcC profile compatibility matches the SPS");
    CHECK(static_cast<uint8_t>(init[body + 3]) == k_sps[3],
          "avcC level matches the SPS");
    CHECK((static_cast<uint8_t>(init[body + 4]) & 0x03) == 3,
          "avcC declares 4-byte NAL lengths");
    const size_t sps_len = (static_cast<size_t>(init[body + 6]) << 8) |
                           static_cast<uint8_t>(init[body + 7]);
    CHECK(sps_len == sizeof(k_sps), "avcC SPS length is the encoder's SPS");
    CHECK(bytes_equal(reinterpret_cast<const uint8_t*>(init.data()) + body + 8,
                      sps_len, k_sps, sizeof(k_sps)),
          "avcC carries the exact SPS bytes");
    const size_t pps_len_at = body + 8 + sps_len + 1;
    const size_t pps_len = (static_cast<size_t>(init[pps_len_at]) << 8) |
                           static_cast<uint8_t>(init[pps_len_at + 1]);
    CHECK(pps_len == sizeof(k_pps), "avcC PPS length is the encoder's PPS");
    CHECK(bytes_equal(
              reinterpret_cast<const uint8_t*>(init.data()) + pps_len_at + 2,
              pps_len, k_pps, sizeof(k_pps)),
          "avcC carries the exact PPS bytes");
  }
  (void)init_bytes;

  // An init segment without parameter sets must not be built.
  fmp4_config bare = cfg;
  bare.sps.clear();
  fmp4_writer bad;
  CHECK(!bad.init(bare), "init refuses a config without SPS/PPS");
  fmp4_config zero = cfg;
  zero.width = 0;
  fmp4_writer bad2;
  CHECK(!bad2.init(zero), "init refuses a zero frame size");
}

static void test_fragments() {
  printf("fMP4 fragments\n");
  fmp4_config cfg;
  cfg.width = 1280;
  cfg.height = 720;
  cfg.sps.assign(k_sps, k_sps + sizeof(k_sps));
  cfg.pps.assign(k_pps, k_pps + sizeof(k_pps));
  fmp4_writer w;
  CHECK(w.init(cfg), "writer is ready");

  const auto au_key1 = annexb({0x65, 0xaa, 0xbb, 0xcc, 0xdd});
  const auto au_inter = annexb({0x41, 0x11, 0x22, 0x33});
  const auto au_key2 = annexb({0x65, 0x44, 0x55, 0x66, 0x77, 0x88});
  std::vector<uint8_t> s1(au_key1.begin(), au_key1.end());
  std::vector<uint8_t> s1_mp4, s2_mp4(au_inter.begin(), au_inter.end());
  std::vector<uint8_t> s2_mp4b, s3_mp4;
  CHECK(fmp4_annexb_to_sample(au_key1.data(), au_key1.size(), &s1_mp4),
        "sample 1 converts");
  CHECK(fmp4_annexb_to_sample(au_inter.data(), au_inter.size(), &s2_mp4b),
        "sample 2 converts");
  CHECK(fmp4_annexb_to_sample(au_key2.data(), au_key2.size(), &s3_mp4),
        "sample 3 converts");
  (void)s1;
  (void)s2_mp4;

  std::string frag;
  // A fragment may only start on a keyframe.
  CHECK(!w.add_sample(s2_mp4b.data(), s2_mp4b.size(), 0, 333333, false, &frag),
        "a non-keyframe with nothing buffered is refused");
  CHECK(!w.add_sample(s1_mp4.data(), s1_mp4.size(), 0, 333333, true, &frag),
        "the first sample only buffers, it does not close a fragment");
  CHECK(w.pending_samples() == 1, "one sample is pending");
  CHECK(!w.add_sample(s2_mp4b.data(), s2_mp4b.size(), 333333, 333333, false,
                      &frag),
        "a non-keyframe buffers");
  CHECK(w.pending_samples() == 2, "two samples are pending");
  CHECK(w.add_sample(s3_mp4.data(), s3_mp4.size(), 666666, 333333, true, &frag),
        "a keyframe closes the previous fragment");
  CHECK(w.pending_samples() == 1, "the keyframe starts the next fragment");

  std::vector<box_span> top;
  CHECK(walk(frag, 0, frag.size(), &top), "fragment boxes are well formed");
  CHECK(top.size() == 2, "a fragment is moof+mdat");
  CHECK(top.size() == 2 && top[0].type == "moof", "first box is moof");
  CHECK(top.size() == 2 && top[1].type == "mdat", "second box is mdat");
  size_t frag_sum = 0;
  for (const auto& b : top) frag_sum += b.size;
  CHECK(frag_sum == frag.size(), "fragment box sizes add up to its length");
  if (top.size() != 2) return;

  std::vector<box_span> moof;
  CHECK(walk(frag, top[0].at + 8, top[0].at + top[0].size, &moof),
        "moof children are well formed");
  const box_span* mfhd = find(moof, "mfhd");
  const box_span* traf = find(moof, "traf");
  CHECK(mfhd != nullptr, "moof carries mfhd");
  CHECK(traf != nullptr, "moof carries traf");
  if (!mfhd || !traf) return;
  CHECK(be32(frag, mfhd->at + 12) == 1, "first fragment sequence number is 1");

  std::vector<box_span> traf_boxes;
  CHECK(walk(frag, traf->at + 8, traf->at + traf->size, &traf_boxes),
        "traf children are well formed");
  const box_span* tfhd = find(traf_boxes, "tfhd");
  const box_span* tfdt = find(traf_boxes, "tfdt");
  const box_span* trun = find(traf_boxes, "trun");
  CHECK(tfhd && tfdt && trun, "traf carries tfhd+tfdt+trun");
  if (!tfhd || !tfdt || !trun) return;
  CHECK(be32(frag, tfhd->at + 12) == 1, "tfhd track_ID is 1");
  CHECK(static_cast<uint8_t>(frag[tfdt->at + 8]) == 1,
        "tfdt is version 1 (64-bit)");
  CHECK(be64(frag, tfdt->at + 12) == 0, "first fragment decodes from t=0");

  const uint32_t sample_count = be32(frag, trun->at + 12);
  CHECK(sample_count == 2, "trun lists both buffered samples");
  const uint32_t data_offset = be32(frag, trun->at + 16);
  const size_t payload_at = static_cast<size_t>(top[1].at) + 8;
  CHECK(top[0].at + data_offset == payload_at,
        "trun data_offset points at the mdat payload");
  const size_t expected_payload = s1_mp4.size() + s2_mp4b.size();
  CHECK(top[1].size == expected_payload + 8,
        "mdat holds exactly the two samples");
  if (sample_count >= 1) {
    const size_t s0 = trun->at + 20;
    CHECK(be32(frag, s0) == 333333, "sample 1 duration is the capture delta");
    CHECK(be32(frag, s0 + 4) == s1_mp4.size(), "sample 1 size matches");
    CHECK((be32(frag, s0 + 8) & 0x00010000u) == 0,
          "sample 1 is a sync sample (no non-sync flag)");
    CHECK(((be32(frag, s0 + 8) >> 24) & 0x3u) == 2,
          "sample 1 depends_on = I (keyframe)");
    const size_t s1_at = s0 + 12;
    CHECK(be32(frag, s1_at + 4) == s2_mp4b.size(), "sample 2 size matches");
    CHECK((be32(frag, s1_at + 8) & 0x00010000u) != 0,
          "sample 2 is marked non-sync");
  }
  // The mdat payload is the concatenation of the samples, in order.
  std::vector<uint8_t> payload(
      reinterpret_cast<const uint8_t*>(frag.data()) + payload_at,
      reinterpret_cast<const uint8_t*>(frag.data()) + payload_at +
          expected_payload);
  std::vector<uint8_t> expected = cat(s1_mp4, s2_mp4b);
  CHECK(payload == expected, "mdat payload is the samples in order");

  // Second fragment: the deferred keyframe plus one more sample, flushed by
  // hand (the recorder stop path). tfdt must advance.
  std::string frag2;
  const auto au_inter2 = annexb({0x41, 0x99});
  std::vector<uint8_t> s4_mp4;
  CHECK(fmp4_annexb_to_sample(au_inter2.data(), au_inter2.size(), &s4_mp4),
        "sample 4 converts");
  CHECK(!w.add_sample(s4_mp4.data(), s4_mp4.size(), 1000000, 333333, false,
                      &frag2),
        "sample 4 buffers");
  CHECK(w.flush(&frag2), "flush closes the buffered run");
  std::vector<box_span> top2;
  CHECK(walk(frag2, 0, frag2.size(), &top2) && top2.size() == 2,
        "second fragment is moof+mdat");
  if (top2.size() == 2) {
    std::vector<box_span> moof2, traf2;
    walk(frag2, top2[0].at + 8, top2[0].at + top2[0].size, &moof2);
    const box_span* traf_b = find(moof2, "traf");
    const box_span* mfhd_b = find(moof2, "mfhd");
    CHECK(mfhd_b && be32(frag2, mfhd_b->at + 12) == 2,
          "second fragment sequence number is 2");
    CHECK(traf_b != nullptr, "second fragment has a traf");
    if (traf_b) {
      walk(frag2, traf_b->at + 8, traf_b->at + traf_b->size, &traf2);
      const box_span* tfdt2 = find(traf2, "tfdt");
      CHECK(tfdt2 && be64(frag2, tfdt2->at + 12) == 666666,
            "second fragment tfdt is the keyframe's decode time (increases)");
    }
  }
}

// ---- settings ------------------------------------------------------------

static void test_settings() {
  printf("stream settings\n");
  host_settings def;
  CHECK(!def.record_enabled, "streaming is off by default");
  CHECK(def.record_bitrate_bps == 12000000, "default bitrate is 12 Mbps");
  CHECK(def.record_width == 0 && def.record_height == 0,
        "default size is native (0x0)");
  CHECK(def.record_fps == 0, "default frame rate is the present rate (0)");

  {
    host_settings s;
    CHECK(s.apply_ini("record_enabled=1\nrecord_bitrate_bps=999\n"
                      "record_width=100\nrecord_height=5000\n"
                      "record_fps=5\n") == 5,
          "the ini applies all five stream keys");
    CHECK(s.record_enabled, "record_enabled=1 turns streaming on");
    CHECK(s.record_bitrate_bps == 1000000, "bitrate clamps up to 1 Mbps");
    CHECK(s.record_width == 320, "width clamps up to 320");
    CHECK(s.record_height == 2160, "height clamps down to 2160");
    CHECK(s.record_fps == 15, "fps clamps up to 15");
  }
  {
    host_settings s;
    s.apply_ini("record_bitrate_bps=999999999\nrecord_width=-5\n"
                "record_height=0\nrecord_fps=100\n");
    CHECK(s.record_bitrate_bps == 50000000, "bitrate clamps down to 50 Mbps");
    CHECK(s.record_width == 0, "a negative width means native (0)");
    CHECK(s.record_height == 0, "height 0 stays native");
    CHECK(s.record_fps == 60, "fps clamps down to 60");
  }
  {
    host_settings s;
    CHECK(s.apply_ini("not_a_record_key=1\nrecord_fps=0\n") == 1,
          "an unknown key is ignored and does not count");
    CHECK(s.record_fps == 0, "fps 0 stays present-rate");
  }
  {
    // Round trip through the file format.
    host_settings s;
    s.record_enabled = true;
    s.record_bitrate_bps = 8000000;
    s.record_width = 1280;
    s.record_height = 720;
    s.record_fps = 30;
    host_settings back;
    back.apply_ini(s.to_ini());
    CHECK(back.record_enabled && back.record_bitrate_bps == 8000000 &&
              back.record_width == 1280 && back.record_height == 720 &&
              back.record_fps == 30,
          "to_ini/apply_ini round trip keeps every stream key");
  }

  // Dashboard JSON.
  {
    host_settings s;
    const std::string json = longan::dashboard_settings_json(s);
    CHECK(json.find("\"record_enabled\":false") != std::string::npos,
          "dashboard JSON shows record_enabled");
    CHECK(json.find("\"record_bitrate_bps\":12000000") != std::string::npos,
          "dashboard JSON shows the bitrate");
    CHECK(json.find("\"record_fps\":0") != std::string::npos,
          "dashboard JSON shows the frame rate");
    CHECK(longan::apply_dashboard_settings(
              "{\"record_enabled\":true,\"record_bitrate_bps\":20000000,"
              "\"record_width\":1920,\"record_height\":1080,\"record_fps\":60}",
              s),
          "dashboard JSON applies the stream keys");
    CHECK(s.record_enabled && s.record_bitrate_bps == 20000000 &&
              s.record_width == 1920 && s.record_height == 1080 &&
              s.record_fps == 60,
          "the applied values are the ones sent");
    CHECK(longan::apply_dashboard_settings(
              "{\"record_fps\":30,\"record_unknown\":1}", s),
          "an unknown dashboard key is ignored, not an error");
    CHECK(s.record_fps == 30, "the known key next to it still applies");
  }
}

// ---- recorder state ------------------------------------------------------

static void test_state_machine() {
  printf("recorder state machine\n");
  record_core core(3, 1024);
  CHECK(!core.active(), "a new recorder is inactive");
  CHECK(!core.failed(), "a new recorder has not failed");
  CHECK(core.acquire_slot() == -1,
        "a frame submitted while off is dropped, not queued");
  CHECK(core.dropped_frames() == 0, "the off path is not a drop");

  CHECK(core.start(), "start succeeds");
  CHECK(core.active(), "start -> active");
  const int a = core.acquire_slot();
  const int b = core.acquire_slot();
  const int c = core.acquire_slot();
  CHECK(a == 0 && b == 1 && c == 2, "the three staging slots are handed out");
  CHECK(core.acquire_slot() == -1, "a fourth slot is refused (drop)");
  CHECK(core.dropped_frames() == 1, "the refused frame is counted as a drop");
  core.release_slot(b);
  CHECK(core.acquire_slot() == 1, "a released slot is reused");
  core.release_slot(0);
  core.release_slot(1);
  core.release_slot(2);

  longan::record_stats st = core.stats();
  CHECK(st.active && st.error.empty(), "stats report an active, healthy run");

  core.stop();
  CHECK(!core.active(), "stop -> inactive");
  CHECK(core.acquire_slot() == -1, "after stop, frames are dropped again");

  record_core failing(3, 1024);
  failing.start();
  failing.fail("the H.264 encoder is not available");
  CHECK(!failing.active(), "fail -> inactive");
  CHECK(failing.failed(), "fail is reported");
  CHECK(failing.error() == "the H.264 encoder is not available",
        "the failure reason is kept for the dashboard and the 503 body");
}

static void test_subscribers() {
  printf("stream subscribers\n");
  record_core core(3, 4096);
  core.start();
  core.set_init_segment("INIT-SEGMENT");

  const int id = core.subscribe();
  CHECK(id > 0 && core.subscribers() == 1, "a client subscribes");
  std::string got;
  bool dropped = false;
  CHECK(core.take(id, &got, 0, &dropped) && got == "INIT-SEGMENT",
        "the init segment is the first bytes a client sees");
  CHECK(core.broadcast("FRAG-1") == 1, "a fragment reaches the one client");
  CHECK(core.take(id, &got, 0, &dropped) && got == "FRAG-1",
        "the client receives the fragment");
  CHECK(core.stats().bytes_sent == std::string("INIT-SEGMENT").size() +
                                       std::string("FRAG-1").size(),
        "bytes_sent counts what the clients actually took");
  core.unsubscribe(id);
  CHECK(core.subscribers() == 0, "an unsubscribed client is gone");

  // A client that connects before the encoder produced the init segment must
  // still get it, first, with an empty queue.
  record_core early(3, 4096);
  early.start();
  const int early_id = early.subscribe();
  CHECK(early.init_segment().empty(), "the init segment is not ready yet");
  early.set_init_segment("LATE-INIT");
  CHECK(early.take(early_id, &got, 0, &dropped) && got == "LATE-INIT",
        "an early client gets the init segment when it becomes available");
  early.unsubscribe(early_id);

  // A client that stops draining is cut loose instead of blocking the encoder.
  record_core slow(3, 120);
  slow.start();
  const int slow_id = slow.subscribe();
  const std::string chunk(60, 'x');
  CHECK(slow.broadcast(chunk) == 1, "the slow client is alive at first");
  CHECK(slow.broadcast(chunk) == 1, "it is alive while under its byte cap");
  CHECK(slow.broadcast(chunk) == 0, "past the cap it is dropped");
  CHECK(!slow.alive(slow_id), "the dropped client is no longer alive");
  CHECK(slow.bytes_dropped() > 0, "the drop is counted");
  CHECK(!slow.take(slow_id, &got, 0, &dropped) && dropped,
        "the dropped client's read reports the drop so its thread exits");

  // Broadcast never waits on a client: a big payload with no reader returns.
  record_core big(3, 4096);
  big.start();
  big.subscribe();
  const std::string huge(4u << 20, 'y');
  CHECK(big.broadcast(huge) == 0, "an oversize fragment drops the client");
}

int main() {
  printf("== record (issue #16 slice 1: video only) ==\n");
  test_annexb_helpers();
  test_init_segment();
  test_fragments();
  test_settings();
  test_state_machine();
  test_subscribers();
  printf("== %d passed, %d failed ==\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
