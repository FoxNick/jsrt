//
//  m3_simd.h -- WebAssembly SIMD (0xFD) execution operations for wasm3.
//
//  This file is included by m3_exec.h inside the M3_COMPILE_OPCODES unit.
//  SIMD semantics are implemented on top of the MIT-licensed simde header-only
//  library vendored in deps/wasm3/simde (see simde/LICENSE).
//
//  All v128 values live in 16-byte aligned slots; no scalar register is used
//  for SIMD operands. Lane/shuffle immediates are decoded by the compiler and
//  passed as inline immediates into the code page.
//

#ifndef m3_simd_h
#define m3_simd_h

#define m3SimdConst()                                                        \
  {                                                                          \
    i32 _dst = immediate(i32);                                               \
    const u8 *p = (const u8 *)_pc;                                           \
    _pc += 2;                                     \
    memcpy((u8 *)_sp + (u32)_dst * sizeof(m3slot_t), p, 16);                 \
  }                                                                          \
  nextOp();

#define m3SimdShuffle()                                                      \
  {                                                                          \
    i32 _sa = immediate(i32);                                                \
    i32 _sb = immediate(i32);                                                \
    i32 _dst = immediate(i32);                                               \
    const u8 *mask = (const u8 *)_pc;                                        \
    _pc += 2;                                     \
    const u8 *_pa = (const u8 *)m3V128Slot(_sa);                             \
    const u8 *_pb = (const u8 *)m3V128Slot(_sb);                             \
    u8 _r[16];                                                               \
    for (int _i = 0; _i < 16; ++_i)                                          \
      _r[_i] = (mask[_i] < 16) ? _pb[mask[_i]] : _pa[mask[_i] & 15];          \
    memcpy((u8 *)_sp + (u32)_dst * sizeof(m3slot_t), _r, 16);                 \
  }                                                                          \
  nextOp();

#define m3SimdSwizzle()                                                      \
  {                                                                          \
    i32 _sa = immediate(i32);                                                \
    i32 _sb = immediate(i32);                                                \
    i32 _dst = immediate(i32);                                               \
    const u8 *_pa = (const u8 *)m3V128Slot(_sb);                             \
    const u8 *_pb = (const u8 *)m3V128Slot(_sa);                             \
    u8 _r[16];                                                               \
    for (int _i = 0; _i < 16; ++_i) _r[_i] = (_pb[_i] < 16) ? _pa[_pb[_i]] : 0;              \
    memcpy((u8 *)_sp + (u32)_dst * sizeof(m3slot_t), _r, 16);                 \
  }                                                                          \
  nextOp();

#define m3SimdBitselect()                                                    \
  {                                                                          \
    i32 _sa = immediate(i32);                                                \
    i32 _sb = immediate(i32);                                                \
    i32 _sm = immediate(i32);                                                \
    i32 _dst = immediate(i32);                                               \
    simde_v128_t _r = simde_wasm_v128_bitselect(                             \
        *m3V128Slot(_sa), *m3V128Slot(_sb), *m3V128Slot(_sm));               \
    memcpy((u8 *)_sp + (u32)_dst * sizeof(m3slot_t), &_r, 16);                \
  }                                                                          \
  nextOp();

#define m3SimdSplat(FN, CTYPE)                                               \
  {                                                                          \
    i32 _src = immediate(i32);                                               \
    i32 _dst = immediate(i32);                                               \
    CTYPE _v;                                                                \
    memcpy(&_v, (const u8 *)_sp + (u32)_src * sizeof(m3slot_t), sizeof(CTYPE)); \
    simde_v128_t _r = FN(_v);                                                \
    memcpy((u8 *)_sp + (u32)_dst * sizeof(m3slot_t), &_r, 16);                \
  }                                                                          \
  nextOp();

d_m3Op(simd_v128_load) { m3SimdLoad(simde_wasm_v128_load, slot(u32), m3ImmU32(), 16); }
d_m3Op(simd_v128_load8x8_s) { m3SimdLoad(simde_wasm_i16x8_load8x8, slot(u32), m3ImmU32(), 8); }
d_m3Op(simd_v128_load8x8_u) { m3SimdLoad(simde_wasm_u16x8_load8x8, slot(u32), m3ImmU32(), 8); }
d_m3Op(simd_v128_load16x4_s) { m3SimdLoad(simde_wasm_i32x4_load16x4, slot(u32), m3ImmU32(), 8); }
d_m3Op(simd_v128_load16x4_u) { m3SimdLoad(simde_wasm_u32x4_load16x4, slot(u32), m3ImmU32(), 8); }
d_m3Op(simd_v128_load32x2_s) { m3SimdLoad(simde_wasm_i64x2_load32x2, slot(u32), m3ImmU32(), 8); }
d_m3Op(simd_v128_load32x2_u) { m3SimdLoad(simde_wasm_u64x2_load32x2, slot(u32), m3ImmU32(), 8); }
d_m3Op(simd_v128_load8_splat) { m3SimdLoad(simde_wasm_v128_load8_splat, slot(u32), m3ImmU32(), 1); }
d_m3Op(simd_v128_load16_splat) { m3SimdLoad(simde_wasm_v128_load16_splat, slot(u32), m3ImmU32(), 2); }
d_m3Op(simd_v128_load32_splat) { m3SimdLoad(simde_wasm_v128_load32_splat, slot(u32), m3ImmU32(), 4); }
d_m3Op(simd_v128_load64_splat) { m3SimdLoad(simde_wasm_v128_load64_splat, slot(u32), m3ImmU32(), 8); }
d_m3Op(simd_v128_store) { m3SimdStore(simde_wasm_v128_store, slot(u32), m3ImmU32(), 16); }
d_m3Op(simd_v128_const) { m3SimdConst(); }
d_m3Op(simd_v8x16_shuffle) { m3SimdShuffle(); }
d_m3Op(simd_v8x16_swizzle) { m3SimdSwizzle(); }
d_m3Op(simd_i8x16_splat) { m3SimdSplat(simde_wasm_i8x16_splat, int32_t); }
d_m3Op(simd_i16x8_splat) { m3SimdSplat(simde_wasm_i16x8_splat, int32_t); }
d_m3Op(simd_i32x4_splat) { m3SimdSplat(simde_wasm_i32x4_splat, int32_t); }
d_m3Op(simd_i64x2_splat) { m3SimdSplat(simde_wasm_i64x2_splat, int64_t); }
d_m3Op(simd_f32x4_splat) { m3SimdSplat(simde_wasm_f32x4_splat, float); }
d_m3Op(simd_f64x2_splat) { m3SimdSplat(simde_wasm_f64x2_splat, double); }
d_m3Op(simd_i8x16_extract_lane_s) { m3SimdExtract(simde_wasm_i8x16_extract_lane, int8_t); }
d_m3Op(simd_i8x16_extract_lane_u) { m3SimdExtract(simde_wasm_u8x16_extract_lane, uint8_t); }
d_m3Op(simd_i8x16_replace_lane) { m3SimdReplace(simde_wasm_i8x16_replace_lane, int8_t); }
d_m3Op(simd_i16x8_extract_lane_s) { m3SimdExtract(simde_wasm_i16x8_extract_lane, int16_t); }
d_m3Op(simd_i16x8_extract_lane_u) { m3SimdExtract(simde_wasm_u16x8_extract_lane, uint16_t); }
d_m3Op(simd_i16x8_replace_lane) { m3SimdReplace(simde_wasm_i16x8_replace_lane, int16_t); }
d_m3Op(simd_i32x4_extract_lane) { m3SimdExtract(simde_wasm_i32x4_extract_lane, int32_t); }
d_m3Op(simd_i32x4_replace_lane) { m3SimdReplace(simde_wasm_i32x4_replace_lane, int32_t); }
d_m3Op(simd_i64x2_extract_lane) { m3SimdExtract(simde_wasm_i64x2_extract_lane, int64_t); }
d_m3Op(simd_i64x2_replace_lane) { m3SimdReplace(simde_wasm_i64x2_replace_lane, int64_t); }
d_m3Op(simd_f32x4_extract_lane) { m3SimdExtract(simde_wasm_f32x4_extract_lane, float); }
d_m3Op(simd_f32x4_replace_lane) { m3SimdReplace(simde_wasm_f32x4_replace_lane, float); }
d_m3Op(simd_f64x2_extract_lane) { m3SimdExtract(simde_wasm_f64x2_extract_lane, double); }
d_m3Op(simd_f64x2_replace_lane) { m3SimdReplace(simde_wasm_f64x2_replace_lane, double); }
d_m3Op(simd_i8x16_eq) { m3SimdBinary(simde_wasm_i8x16_eq); }
d_m3Op(simd_i8x16_ne) { m3SimdBinary(simde_wasm_i8x16_ne); }
d_m3Op(simd_i8x16_lt_s) { m3SimdBinary(simde_wasm_i8x16_lt); }
d_m3Op(simd_i8x16_lt_u) { m3SimdBinary(simde_wasm_u8x16_lt); }
d_m3Op(simd_i8x16_gt_s) { m3SimdBinary(simde_wasm_i8x16_gt); }
d_m3Op(simd_i8x16_gt_u) { m3SimdBinary(simde_wasm_u8x16_gt); }
d_m3Op(simd_i8x16_le_s) { m3SimdBinary(simde_wasm_i8x16_le); }
d_m3Op(simd_i8x16_le_u) { m3SimdBinary(simde_wasm_u8x16_le); }
d_m3Op(simd_i8x16_ge_s) { m3SimdBinary(simde_wasm_i8x16_ge); }
d_m3Op(simd_i8x16_ge_u) { m3SimdBinary(simde_wasm_u8x16_ge); }
d_m3Op(simd_i16x8_eq) { m3SimdBinary(simde_wasm_i16x8_eq); }
d_m3Op(simd_i16x8_ne) { m3SimdBinary(simde_wasm_i16x8_ne); }
d_m3Op(simd_i16x8_lt_s) { m3SimdBinary(simde_wasm_i16x8_lt); }
d_m3Op(simd_i16x8_lt_u) { m3SimdBinary(simde_wasm_u16x8_lt); }
d_m3Op(simd_i16x8_gt_s) { m3SimdBinary(simde_wasm_i16x8_gt); }
d_m3Op(simd_i16x8_gt_u) { m3SimdBinary(simde_wasm_u16x8_gt); }
d_m3Op(simd_i16x8_le_s) { m3SimdBinary(simde_wasm_i16x8_le); }
d_m3Op(simd_i16x8_le_u) { m3SimdBinary(simde_wasm_u16x8_le); }
d_m3Op(simd_i16x8_ge_s) { m3SimdBinary(simde_wasm_i16x8_ge); }
d_m3Op(simd_i16x8_ge_u) { m3SimdBinary(simde_wasm_u16x8_ge); }
d_m3Op(simd_i32x4_eq) { m3SimdBinary(simde_wasm_i32x4_eq); }
d_m3Op(simd_i32x4_ne) { m3SimdBinary(simde_wasm_i32x4_ne); }
d_m3Op(simd_i32x4_lt_s) { m3SimdBinary(simde_wasm_i32x4_lt); }
d_m3Op(simd_i32x4_lt_u) { m3SimdBinary(simde_wasm_u32x4_lt); }
d_m3Op(simd_i32x4_gt_s) { m3SimdBinary(simde_wasm_i32x4_gt); }
d_m3Op(simd_i32x4_gt_u) { m3SimdBinary(simde_wasm_u32x4_gt); }
d_m3Op(simd_i32x4_le_s) { m3SimdBinary(simde_wasm_i32x4_le); }
d_m3Op(simd_i32x4_le_u) { m3SimdBinary(simde_wasm_u32x4_le); }
d_m3Op(simd_i32x4_ge_s) { m3SimdBinary(simde_wasm_i32x4_ge); }
d_m3Op(simd_i32x4_ge_u) { m3SimdBinary(simde_wasm_u32x4_ge); }
d_m3Op(simd_f32x4_eq) { m3SimdBinary(simde_wasm_f32x4_eq); }
d_m3Op(simd_f32x4_ne) { m3SimdBinary(simde_wasm_f32x4_ne); }
d_m3Op(simd_f32x4_lt) { m3SimdBinary(simde_wasm_f32x4_lt); }
d_m3Op(simd_f32x4_gt) { m3SimdBinary(simde_wasm_f32x4_gt); }
d_m3Op(simd_f32x4_le) { m3SimdBinary(simde_wasm_f32x4_le); }
d_m3Op(simd_f32x4_ge) { m3SimdBinary(simde_wasm_f32x4_ge); }
d_m3Op(simd_f64x2_eq) { m3SimdBinary(simde_wasm_f64x2_eq); }
d_m3Op(simd_f64x2_ne) { m3SimdBinary(simde_wasm_f64x2_ne); }
d_m3Op(simd_f64x2_lt) { m3SimdBinary(simde_wasm_f64x2_lt); }
d_m3Op(simd_f64x2_gt) { m3SimdBinary(simde_wasm_f64x2_gt); }
d_m3Op(simd_f64x2_le) { m3SimdBinary(simde_wasm_f64x2_le); }
d_m3Op(simd_f64x2_ge) { m3SimdBinary(simde_wasm_f64x2_ge); }
d_m3Op(simd_v128_not) { m3SimdUnary(simde_wasm_v128_not); }
d_m3Op(simd_v128_and) { m3SimdBinary(simde_wasm_v128_and); }
d_m3Op(simd_v128_andnot) { m3SimdBinary(simde_wasm_v128_andnot); }
d_m3Op(simd_v128_or) { m3SimdBinary(simde_wasm_v128_or); }
d_m3Op(simd_v128_xor) { m3SimdBinary(simde_wasm_v128_xor); }
d_m3Op(simd_v128_bitselect) { m3SimdBitselect(); }
d_m3Op(simd_v128_any_true) { m3SimdReduce(simde_wasm_v128_any_true, u32); }
d_m3Op(simd_v128_load8_lane) { m3SimdLaneLoad(simde_wasm_v128_load8_lane, 1); }
d_m3Op(simd_v128_load16_lane) { m3SimdLaneLoad(simde_wasm_v128_load16_lane, 2); }
d_m3Op(simd_v128_load32_lane) { m3SimdLaneLoad(simde_wasm_v128_load32_lane, 4); }
d_m3Op(simd_v128_load64_lane) { m3SimdLaneLoad(simde_wasm_v128_load64_lane, 8); }
d_m3Op(simd_v128_store8_lane) { m3SimdLaneStore(simde_wasm_v128_store8_lane, 1); }
d_m3Op(simd_v128_store16_lane) { m3SimdLaneStore(simde_wasm_v128_store16_lane, 2); }
d_m3Op(simd_v128_store32_lane) { m3SimdLaneStore(simde_wasm_v128_store32_lane, 4); }
d_m3Op(simd_v128_store64_lane) { m3SimdLaneStore(simde_wasm_v128_store64_lane, 8); }
d_m3Op(simd_v128_load32_zero) { m3SimdLoad(simde_wasm_v128_load32_zero, slot(u32), m3ImmU32(), 4); }
d_m3Op(simd_v128_load64_zero) { m3SimdLoad(simde_wasm_v128_load64_zero, slot(u32), m3ImmU32(), 8); }
d_m3Op(simd_f32x4_demote_f64x2_zero) { m3SimdUnary(simde_wasm_f32x4_demote_f64x2_zero); }
d_m3Op(simd_f64x2_promote_low_f32x4_zero) { m3SimdUnary(simde_wasm_f64x2_promote_low_f32x4); }
d_m3Op(simd_i8x16_abs) { m3SimdUnary(simde_wasm_i8x16_abs); }
d_m3Op(simd_i8x16_neg) { m3SimdUnary(simde_wasm_i8x16_neg); }
d_m3Op(simd_i8x16_popcnt) { m3SimdUnary(simde_wasm_i8x16_popcnt); }
d_m3Op(simd_i8x16_all_true) { m3SimdReduce(simde_wasm_i8x16_all_true, u32); }
d_m3Op(simd_i8x16_bitmask) { m3SimdReduce(simde_wasm_i8x16_bitmask, u32); }
d_m3Op(simd_i8x16_narrow_i16x8_s) { m3SimdBinary(simde_wasm_i8x16_narrow_i16x8); }
d_m3Op(simd_i8x16_narrow_i16x8_u) { m3SimdBinary(simde_wasm_u8x16_narrow_i16x8); }
d_m3Op(simd_f32x4_ceil) { m3SimdUnary(simde_wasm_f32x4_ceil); }
d_m3Op(simd_f32x4_floor) { m3SimdUnary(simde_wasm_f32x4_floor); }
d_m3Op(simd_f32x4_trunc) { m3SimdUnary(simde_wasm_f32x4_trunc); }
d_m3Op(simd_f32x4_nearest) { m3SimdUnary(simde_wasm_f32x4_nearest); }
d_m3Op(simd_i8x16_shl) { m3SimdShift(simde_wasm_i8x16_shl); }
d_m3Op(simd_i8x16_shr_s) { m3SimdShift(simde_wasm_i8x16_shr); }
d_m3Op(simd_i8x16_shr_u) { m3SimdShift(simde_wasm_u8x16_shr); }
d_m3Op(simd_i8x16_add) { m3SimdBinary(simde_wasm_i8x16_add); }
d_m3Op(simd_i8x16_add_sat_s) { m3SimdBinary(simde_wasm_i8x16_add_sat); }
d_m3Op(simd_i8x16_add_sat_u) { m3SimdBinary(simde_wasm_u8x16_add_sat); }
d_m3Op(simd_i8x16_sub) { m3SimdBinary(simde_wasm_i8x16_sub); }
d_m3Op(simd_i8x16_sub_sat_s) { m3SimdBinary(simde_wasm_i8x16_sub_sat); }
d_m3Op(simd_i8x16_sub_sat_u) { m3SimdBinary(simde_wasm_u8x16_sub_sat); }
d_m3Op(simd_f64x2_ceil) { m3SimdUnary(simde_wasm_f64x2_ceil); }
d_m3Op(simd_f64x2_floor) { m3SimdUnary(simde_wasm_f64x2_floor); }
d_m3Op(simd_i8x16_min_s) { m3SimdBinary(simde_wasm_i8x16_min); }
d_m3Op(simd_i8x16_min_u) { m3SimdBinary(simde_wasm_u8x16_min); }
d_m3Op(simd_i8x16_max_s) { m3SimdBinary(simde_wasm_i8x16_max); }
d_m3Op(simd_i8x16_max_u) { m3SimdBinary(simde_wasm_u8x16_max); }
d_m3Op(simd_f64x2_trunc) { m3SimdUnary(simde_wasm_f64x2_trunc); }
d_m3Op(simd_i8x16_avgr_u) { m3SimdBinary(simde_wasm_u8x16_avgr); }
d_m3Op(simd_i16x8_extadd_pairwise_i8x16_s) { m3SimdUnary(simde_wasm_i16x8_extadd_pairwise_i8x16); }
d_m3Op(simd_i16x8_extadd_pairwise_i8x16_u) { m3SimdUnary(simde_wasm_u16x8_extadd_pairwise_u8x16); }
d_m3Op(simd_i32x4_extadd_pairwise_i16x8_s) { m3SimdUnary(simde_wasm_i32x4_extadd_pairwise_i16x8); }
d_m3Op(simd_i32x4_extadd_pairwise_i16x8_u) { m3SimdUnary(simde_wasm_u32x4_extadd_pairwise_u16x8); }
d_m3Op(simd_i16x8_abs) { m3SimdUnary(simde_wasm_i16x8_abs); }
d_m3Op(simd_i16x8_neg) { m3SimdUnary(simde_wasm_i16x8_neg); }
d_m3Op(simd_i16x8_q15mulr_sat_s) { m3SimdBinary(simde_wasm_i16x8_q15mulr_sat); }
d_m3Op(simd_i16x8_all_true) { m3SimdReduce(simde_wasm_i16x8_all_true, u32); }
d_m3Op(simd_i16x8_bitmask) { m3SimdReduce(simde_wasm_i16x8_bitmask, u32); }
d_m3Op(simd_i16x8_narrow_i32x4_s) { m3SimdBinary(simde_wasm_i16x8_narrow_i32x4); }
d_m3Op(simd_i16x8_narrow_i32x4_u) { m3SimdBinary(simde_wasm_u16x8_narrow_i32x4); }
d_m3Op(simd_i16x8_extend_low_i8x16_s) { m3SimdUnary(simde_wasm_i16x8_extend_low_i8x16); }
d_m3Op(simd_i16x8_extend_high_i8x16_s) { m3SimdUnary(simde_wasm_i16x8_extend_high_i8x16); }
d_m3Op(simd_i16x8_extend_low_i8x16_u) { m3SimdUnary(simde_wasm_u16x8_extend_low_u8x16); }
d_m3Op(simd_i16x8_extend_high_i8x16_u) { m3SimdUnary(simde_wasm_u16x8_extend_high_u8x16); }
d_m3Op(simd_i16x8_shl) { m3SimdShift(simde_wasm_i16x8_shl); }
d_m3Op(simd_i16x8_shr_s) { m3SimdShift(simde_wasm_i16x8_shr); }
d_m3Op(simd_i16x8_shr_u) { m3SimdShift(simde_wasm_u16x8_shr); }
d_m3Op(simd_i16x8_add) { m3SimdBinary(simde_wasm_i16x8_add); }
d_m3Op(simd_i16x8_add_sat_s) { m3SimdBinary(simde_wasm_i16x8_add_sat); }
d_m3Op(simd_i16x8_add_sat_u) { m3SimdBinary(simde_wasm_u16x8_add_sat); }
d_m3Op(simd_i16x8_sub) { m3SimdBinary(simde_wasm_i16x8_sub); }
d_m3Op(simd_i16x8_sub_sat_s) { m3SimdBinary(simde_wasm_i16x8_sub_sat); }
d_m3Op(simd_i16x8_sub_sat_u) { m3SimdBinary(simde_wasm_u16x8_sub_sat); }
d_m3Op(simd_f64x2_nearest) { m3SimdUnary(simde_wasm_f64x2_nearest); }
d_m3Op(simd_i16x8_mul) { m3SimdBinary(simde_wasm_i16x8_mul); }
d_m3Op(simd_i16x8_min_s) { m3SimdBinary(simde_wasm_i16x8_min); }
d_m3Op(simd_i16x8_min_u) { m3SimdBinary(simde_wasm_u16x8_min); }
d_m3Op(simd_i16x8_max_s) { m3SimdBinary(simde_wasm_i16x8_max); }
d_m3Op(simd_i16x8_max_u) { m3SimdBinary(simde_wasm_u16x8_max); }
d_m3Op(simd_i16x8_avgr_u) { m3SimdBinary(simde_wasm_u16x8_avgr); }
d_m3Op(simd_i16x8_extmul_low_i8x16_s) { m3SimdBinary(simde_wasm_i16x8_extmul_low_i8x16); }
d_m3Op(simd_i16x8_extmul_high_i8x16_s) { m3SimdBinary(simde_wasm_i16x8_extmul_high_i8x16); }
d_m3Op(simd_i16x8_extmul_low_i8x16_u) { m3SimdBinary(simde_wasm_u16x8_extmul_low_u8x16); }
d_m3Op(simd_i16x8_extmul_high_i8x16_u) { m3SimdBinary(simde_wasm_u16x8_extmul_high_u8x16); }
d_m3Op(simd_i32x4_abs) { m3SimdUnary(simde_wasm_i32x4_abs); }
d_m3Op(simd_i32x4_neg) { m3SimdUnary(simde_wasm_i32x4_neg); }
d_m3Op(simd_i32x4_all_true) { m3SimdReduce(simde_wasm_i32x4_all_true, u32); }
d_m3Op(simd_i32x4_bitmask) { m3SimdReduce(simde_wasm_i32x4_bitmask, u32); }
d_m3Op(simd_i32x4_extend_low_i16x8_s) { m3SimdUnary(simde_wasm_i32x4_extend_low_i16x8); }
d_m3Op(simd_i32x4_extend_high_i16x8_s) { m3SimdUnary(simde_wasm_i32x4_extend_high_i16x8); }
d_m3Op(simd_i32x4_extend_low_i16x8_u) { m3SimdUnary(simde_wasm_u32x4_extend_low_u16x8); }
d_m3Op(simd_i32x4_extend_high_i16x8_u) { m3SimdUnary(simde_wasm_u32x4_extend_high_u16x8); }
d_m3Op(simd_i32x4_shl) { m3SimdShift(simde_wasm_i32x4_shl); }
d_m3Op(simd_i32x4_shr_s) { m3SimdShift(simde_wasm_i32x4_shr); }
d_m3Op(simd_i32x4_shr_u) { m3SimdShift(simde_wasm_u32x4_shr); }
d_m3Op(simd_i32x4_add) { m3SimdBinary(simde_wasm_i32x4_add); }
d_m3Op(simd_i32x4_sub) { m3SimdBinary(simde_wasm_i32x4_sub); }
d_m3Op(simd_i32x4_mul) { m3SimdBinary(simde_wasm_i32x4_mul); }
d_m3Op(simd_i32x4_min_s) { m3SimdBinary(simde_wasm_i32x4_min); }
d_m3Op(simd_i32x4_min_u) { m3SimdBinary(simde_wasm_u32x4_min); }
d_m3Op(simd_i32x4_max_s) { m3SimdBinary(simde_wasm_i32x4_max); }
d_m3Op(simd_i32x4_max_u) { m3SimdBinary(simde_wasm_u32x4_max); }
d_m3Op(simd_i32x4_dot_i16x8_s) { m3SimdBinary(simde_wasm_i32x4_dot_i16x8); }
d_m3Op(simd_i32x4_extmul_low_i16x8_s) { m3SimdBinary(simde_wasm_i32x4_extmul_low_i16x8); }
d_m3Op(simd_i32x4_extmul_high_i16x8_s) { m3SimdBinary(simde_wasm_i32x4_extmul_high_i16x8); }
d_m3Op(simd_i32x4_extmul_low_i16x8_u) { m3SimdBinary(simde_wasm_u32x4_extmul_low_u16x8); }
d_m3Op(simd_i32x4_extmul_high_i16x8_u) { m3SimdBinary(simde_wasm_u32x4_extmul_high_u16x8); }
d_m3Op(simd_i64x2_abs) { m3SimdUnary(simde_wasm_i64x2_abs); }
d_m3Op(simd_i64x2_neg) { m3SimdUnary(simde_wasm_i64x2_neg); }
d_m3Op(simd_i64x2_all_true) { m3SimdReduce(simde_wasm_i64x2_all_true, u32); }
d_m3Op(simd_i64x2_bitmask) { m3SimdReduce(simde_wasm_i64x2_bitmask, u32); }
d_m3Op(simd_i64x2_extend_low_i32x4_s) { m3SimdUnary(simde_wasm_i64x2_extend_low_i32x4); }
d_m3Op(simd_i64x2_extend_high_i32x4_s) { m3SimdUnary(simde_wasm_i64x2_extend_high_i32x4); }
d_m3Op(simd_i64x2_extend_low_i32x4_u) { m3SimdUnary(simde_wasm_u64x2_extend_low_u32x4); }
d_m3Op(simd_i64x2_extend_high_i32x4_u) { m3SimdUnary(simde_wasm_u64x2_extend_high_u32x4); }
d_m3Op(simd_i64x2_shl) { m3SimdShift(simde_wasm_i64x2_shl); }
d_m3Op(simd_i64x2_shr_s) { m3SimdShift(simde_wasm_i64x2_shr); }
d_m3Op(simd_i64x2_shr_u) { m3SimdShift(simde_wasm_u64x2_shr); }
d_m3Op(simd_i64x2_add) { m3SimdBinary(simde_wasm_i64x2_add); }
d_m3Op(simd_i64x2_sub) { m3SimdBinary(simde_wasm_i64x2_sub); }
d_m3Op(simd_i64x2_mul) { m3SimdBinary(simde_wasm_i64x2_mul); }
d_m3Op(simd_i64x2_eq) { m3SimdBinary(simde_wasm_i64x2_eq); }
d_m3Op(simd_i64x2_ne) { m3SimdBinary(simde_wasm_i64x2_ne); }
d_m3Op(simd_i64x2_lt_s) { m3SimdBinary(simde_wasm_i64x2_lt); }
d_m3Op(simd_i64x2_gt_s) { m3SimdBinary(simde_wasm_i64x2_gt); }
d_m3Op(simd_i64x2_le_s) { m3SimdBinary(simde_wasm_i64x2_le); }
d_m3Op(simd_i64x2_ge_s) { m3SimdBinary(simde_wasm_i64x2_ge); }
d_m3Op(simd_i64x2_extmul_low_i32x4_s) { m3SimdBinary(simde_wasm_i64x2_extmul_low_i32x4); }
d_m3Op(simd_i64x2_extmul_high_i32x4_s) { m3SimdBinary(simde_wasm_i64x2_extmul_high_i32x4); }
d_m3Op(simd_i64x2_extmul_low_i32x4_u) { m3SimdBinary(simde_wasm_u64x2_extmul_low_u32x4); }
d_m3Op(simd_i64x2_extmul_high_i32x4_u) { m3SimdBinary(simde_wasm_u64x2_extmul_high_u32x4); }
d_m3Op(simd_f32x4_abs) { m3SimdUnary(simde_wasm_f32x4_abs); }
d_m3Op(simd_f32x4_neg) { m3SimdUnary(simde_wasm_f32x4_neg); }
d_m3Op(simd_f32x4_sqrt) { m3SimdUnary(simde_wasm_f32x4_sqrt); }
d_m3Op(simd_f32x4_add) { m3SimdBinary(simde_wasm_f32x4_add); }
d_m3Op(simd_f32x4_sub) { m3SimdBinary(simde_wasm_f32x4_sub); }
d_m3Op(simd_f32x4_mul) { m3SimdBinary(simde_wasm_f32x4_mul); }
d_m3Op(simd_f32x4_div) { m3SimdBinary(simde_wasm_f32x4_div); }
d_m3Op(simd_f32x4_min) { m3SimdBinary(simde_wasm_f32x4_min); }
d_m3Op(simd_f32x4_max) { m3SimdBinary(simde_wasm_f32x4_max); }
d_m3Op(simd_f32x4_pmin) { m3SimdBinary(simde_wasm_f32x4_pmin); }
d_m3Op(simd_f32x4_pmax) { m3SimdBinary(simde_wasm_f32x4_pmax); }
d_m3Op(simd_f64x2_abs) { m3SimdUnary(simde_wasm_f64x2_abs); }
d_m3Op(simd_f64x2_neg) { m3SimdUnary(simde_wasm_f64x2_neg); }
d_m3Op(simd_f64x2_sqrt) { m3SimdUnary(simde_wasm_f64x2_sqrt); }
d_m3Op(simd_f64x2_add) { m3SimdBinary(simde_wasm_f64x2_add); }
d_m3Op(simd_f64x2_sub) { m3SimdBinary(simde_wasm_f64x2_sub); }
d_m3Op(simd_f64x2_mul) { m3SimdBinary(simde_wasm_f64x2_mul); }
d_m3Op(simd_f64x2_div) { m3SimdBinary(simde_wasm_f64x2_div); }
d_m3Op(simd_f64x2_min) { m3SimdBinary(simde_wasm_f64x2_min); }
d_m3Op(simd_f64x2_max) { m3SimdBinary(simde_wasm_f64x2_max); }
d_m3Op(simd_f64x2_pmin) { m3SimdBinary(simde_wasm_f64x2_pmin); }
d_m3Op(simd_f64x2_pmax) { m3SimdBinary(simde_wasm_f64x2_pmax); }
d_m3Op(simd_i32x4_trunc_sat_f32x4_s) { m3SimdUnary(simde_wasm_i32x4_trunc_sat_f32x4); }
d_m3Op(simd_i32x4_trunc_sat_f32x4_u) { m3SimdUnary(simde_wasm_u32x4_trunc_sat_f32x4); }
d_m3Op(simd_f32x4_convert_i32x4_s) { m3SimdUnary(simde_wasm_f32x4_convert_i32x4); }
d_m3Op(simd_f32x4_convert_i32x4_u) { m3SimdUnary(simde_wasm_f32x4_convert_u32x4); }
d_m3Op(simd_i32x4_trunc_sat_f64x2_s_zero) { m3SimdUnary(simde_wasm_i32x4_trunc_sat_f64x2_zero); }
d_m3Op(simd_i32x4_trunc_sat_f64x2_u_zero) { m3SimdUnary(simde_wasm_u32x4_trunc_sat_f64x2_zero); }
d_m3Op(simd_f64x2_convert_low_i32x4_s) { m3SimdUnary(simde_wasm_f64x2_convert_low_i32x4); }
d_m3Op(simd_f64x2_convert_low_i32x4_u) { m3SimdUnary(simde_wasm_f64x2_convert_low_u32x4); }

#endif // m3_simd_h
