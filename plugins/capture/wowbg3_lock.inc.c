// wowbg3_lock.inc.c: the frame packet's records, shared by the Vulkan layer (wowbg3_wd.inc.c, wowbg3_pace.inc.c) and the
// Metal plugin (wowbg3_render_mtl.m). No GPU calls.
//
// Lockstep (compose words "wdlock wdgcam"): each BG3 frame tells benilla the camera it is drawn with, benilla draws one
// WoW frame for exactly that camera and tags it with the record's seq (WBF1 40), and BG3's frame is held until that
// WoW frame is there. The camera is BG3's own, read from the frame's view constants, written as a camera record of the
// kind the main plugin writes (BGC1, 96 bytes) with a seq of its own range (WDG_SEQ set), so both sides can tell it
// from the plugin's records.
#ifndef WDG_SEQ
#define WDG_SEQ 0x40000000u
#endif
// The camera record of a BG3 frame: `base` (the newest record of the plugin's: everything but the camera is taken
// from it) with the view block's eye, forward and up in WoW's frame (world mode's mapping: BG3's point `centre` is
// WoW's point `wow`, a WoW yard 0.9144 m), the vertical field of view and the aspect from the view-projection's
// columns, and `seq` in both of its seq fields. v: the eleven floats written (for a log). 0: not a projection.
static int wdg_record(uint8_t c[96], const uint8_t base[96], const float re[3], const float rf[3], const float ru[3], const float vp[16],
                      const float centre[3], const float wow[3], uint32_t seq, float v[11]) {
    const double rx = sqrt((double)vp[0] * vp[0] + (double)vp[4] * vp[4] + (double)vp[8] * vp[8]);
    const double ry = sqrt((double)vp[1] * vp[1] + (double)vp[5] * vp[5] + (double)vp[9] * vp[9]);
    const double rw = sqrt((double)vp[3] * vp[3] + (double)vp[7] * vp[7] + (double)vp[11] * vp[11]);
    if (!(rx > 0 && ry > 0 && rw > 0)) return 0;
    const double yd = 0.9144, tany = rw / ry, tanx = rw / rx;
    const float val[11] = {(float)(wow[0] - (re[2] - centre[2]) / yd), (float)(wow[1] + (re[0] - centre[0]) / yd),
                           (float)(wow[2] + (re[1] - centre[1]) / yd), -rf[2], rf[0], rf[1], -ru[2], ru[0], ru[1],
                           (float)(2.0 * atan(tany)), (float)(tanx / tany)};
    memcpy(c, base, 96);
    memcpy(c + 4, &seq, 4);
    memcpy(c + 8, val, sizeof val);
    memcpy(c + 64, &seq, 4);
    if (v) memcpy(v, val, sizeof val);
    return 1;
}
// tavpose.bin's header: "TVP1", plan seq, frame, mesh count (u32), wall time f64. 24 bytes.
static size_t tvp1_head(uint8_t* p, uint32_t plan_seq, uint32_t frame, uint32_t meshes) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    const double t = (double)now.tv_sec + now.tv_nsec * 1e-9;
    const uint32_t h32[4] = {0x31505654u /* TVP1 */, plan_seq, frame, meshes};
    memcpy(p, h32, 16);
    memcpy(p + 16, &t, 8);
    return 24;
}
// The packet trailer appended to tavpose.bin (128 bytes, after the mesh records; readers that stop after the records
// ignore it): "TVC1", frame u32 (the header's), present time f64 (monotonic s), present index u64, the camera record
// (96 bytes), its seq u32 (0 none), "TVC1".
#define TVC1_BYTES 128
static void tvc1_put(uint8_t* p, uint32_t frame, double t, uint64_t idx, const uint8_t cam[96], uint32_t seq) {
    memcpy(p, "TVC1", 4);
    memcpy(p + 4, &frame, 4);
    memcpy(p + 8, &t, 8);
    memcpy(p + 16, &idx, 8);
    memcpy(p + 24, cam, 96);
    memcpy(p + 120, &seq, 4);
    memcpy(p + 124, "TVC1", 4);
}
