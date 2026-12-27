//
//  m3_simd_compile.h -- WebAssembly SIMD (0xFD) compiler support for wasm3.
//
//  Included from m3_compile.c. SIMD operands always live in slots (v128 uses
//  four 32-bit slots); no scalar register is ever allocated for a v128 value.
//

#ifndef m3_simd_compile_h
#define m3_simd_compile_h

#define v_128 c_m3Type_v128

static M3Result EmitRval64(IM3Compilation o, u64 v) {
  M3Result result = EnsureCodePageNumLines(o, (M3_SIZEOF_PTR == 4) ? 2 : 1);
  if (not result) EmitWord64(o->page, v);
  return result;
}

static void EmitRval128(IM3Compilation o, const void *v) {
  EmitWord64(o->page, *(const u64 *)v);
  EmitWord64(o->page, *((const u64 *)v + 1));
}

// Spill register-held stack values into real slots bottom-to-top.
static M3Result SpillStackToSlots(IM3Compilation o, u16 count) {
  M3Result result = m3Err_none;
  for (u16 i = 0; i < count; ++i) {
    i16 idx = GetStackTopIndex(o) - (count - 1 - i);
    if (idx < 0) _throw(m3Err_functionStackUnderrun);
    if (not IsStackIndexInRegister(o, idx)) continue;
    u8 type = GetStackTypeFromBottom(o, (u16)idx);
    u32 regSelect = (o->wasmStack[idx] == d_m3Fp0SlotAlias) ? 1 : 0;
    DeallocateRegister(o, regSelect);
    u16 slot = c_slotUnused;
    _(AllocateSlots(o, &slot, type));
    o->wasmStack[idx] = slot;
    _(EmitOp(o, c_setSetOps[type]));
    EmitSlotOffset(o, slot);
  }
_catch:
  return result;
}

static M3Result EnsureStackInSlots(IM3Compilation o, u16 count) {
  (void)count;
  return PreserveRegisters(o);
}

// Compile one 0xFD SIMD instruction.
static M3Result Compile_SIMDByKind(IM3Compilation o, u32 sub, IM3Operation op, u32 memoryOffset);

static M3Result Compile_SIMD(IM3Compilation o, m3opcode_t i_opcode) {
  M3Result result = m3Err_none;
  u32 sub = i_opcode & 0xFF;
  IM3OpInfo opInfo = GetOpInfo(i_opcode);
  _throwif(m3Err_unknownOpcode, not opInfo or not opInfo->operations[0]);

  // Parse_InitExpr calls CompileBlockStatements with runtime == NULL purely
  // to locate the end of an init expression; no code page is available.
  if (not o->runtime) {
    u32 alignHint = 0, memoryOffset = 0;
    bool hasMemImm = (sub <= 11) || (sub >= 84 && sub <= 93);
    if (hasMemImm) {
      _(ReadLEB_u32(&alignHint, &o->wasm, o->wasmEnd));
      _(ReadLEB_u32(&memoryOffset, &o->wasm, o->wasmEnd));
    }
    if (sub == 12) o->wasm += 16;
    else if (sub == 13) o->wasm += 16;
    else if ((sub >= 21 && sub <= 34) || (sub >= 84 && sub <= 91)) {
      u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
    }
    return m3Err_none;
  }

  _(PreserveRegisters(o));

  u32 alignHint = 0, memoryOffset = 0;
  bool hasMemImm = (sub <= 11) || (sub >= 84 && sub <= 93);
  if (hasMemImm) {
    _(ReadLEB_u32(&alignHint, &o->wasm, o->wasmEnd));
    _(ReadLEB_u32(&memoryOffset, &o->wasm, o->wasmEnd));
  }
  (void)alignHint;

  switch (sub) {
    case 12: {
      u8 bytes[16];
      _(Read_u64((u64 *)bytes, &o->wasm, o->wasmEnd));
      _(Read_u64((u64 *)(bytes + 8), &o->wasm, o->wasmEnd));
      _(EnsureCodePageNumLines(o, 8));
      _(EmitOp(o, op_Const128));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      EmitRval128(o, bytes);
      break;
    }
    case 13: {
      u8 mask[16];
      for (u32 i = 0; i < 16; ++i) {
        _(Read_u8(&mask[i], &o->wasm, o->wasmEnd));
        _throwif("invalid shuffle lane", mask[i] >= 32);
      }
      _(EnsureStackInSlots(o, 2));
      _(EnsureCodePageNumLines(o, 12));
      _(EmitOp(o, op_simd_v8x16_shuffle));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      EmitRval128(o, mask);
      break;
    }
    default: {
      _(Compile_SIMDByKind(o, sub, opInfo->operations[0], memoryOffset));
      break;
    }
  }
_catch:
  return result;
}


static M3Result Compile_SIMDByKind(IM3Compilation o, u32 sub, IM3Operation op, u32 memoryOffset) {
  M3Result result = m3Err_none;
  (void)op;
  switch (sub) {
    case 0: { // v128_load
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 1: { // v128_load8x8_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load8x8_s));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 2: { // v128_load8x8_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load8x8_u));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 3: { // v128_load16x4_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load16x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 4: { // v128_load16x4_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load16x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 5: { // v128_load32x2_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load32x2_s));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 6: { // v128_load32x2_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load32x2_u));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 7: { // v128_load8_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load8_splat));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 8: { // v128_load16_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load16_splat));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 9: { // v128_load32_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load32_splat));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 10: { // v128_load64_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load64_splat));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 11: { // v128_store
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_v128_store));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(Pop(o));
      break;
    }
    case 14: { // v8x16_swizzle
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v8x16_swizzle));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // b (indices, top)
      _(Pop(o));  // b
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // a (data)
      _(Pop(o));  // a
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 15: { // i8x16_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i8x16_splat));
      _(EmitSlotNumOfStackTopAndPop(o));  // scalar
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 16: { // i16x8_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_splat));
      _(EmitSlotNumOfStackTopAndPop(o));  // scalar
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 17: { // i32x4_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_splat));
      _(EmitSlotNumOfStackTopAndPop(o));  // scalar
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 18: { // i64x2_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_splat));
      _(EmitSlotNumOfStackTopAndPop(o));  // scalar
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 19: { // f32x4_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_splat));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // scalar
      _(Pop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 20: { // f64x2_splat
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_splat));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // scalar
      _(Pop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 21: { // i8x16_extract_lane_s
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 16);
      _(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i8x16_extract_lane_s));
      u16 _v128slot = GetStackTopSlotNumber(o);
      EmitSlotOffset(o, _v128slot);  // v128
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(Push(o, c_m3Type_i32, _v128slot));
      break;
    }
    case 22: { // i8x16_extract_lane_u
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 16);
      _(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i8x16_extract_lane_u));
      u16 _v128slot = GetStackTopSlotNumber(o);
      EmitSlotOffset(o, _v128slot);  // v128
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(Push(o, c_m3Type_i32, _v128slot));
      break;
    }
    case 23: { // i8x16_replace_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 16);
      _(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_replace_lane));
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // v128
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // scalar
      _(Pop(o));
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 24: { // i16x8_extract_lane_s
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 8);
      _(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_extract_lane_s));
      u16 _v128slot = GetStackTopSlotNumber(o);
      EmitSlotOffset(o, _v128slot);  // v128
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(Push(o, c_m3Type_i32, _v128slot));
      break;
    }
    case 25: { // i16x8_extract_lane_u
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 8);
      _(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_extract_lane_u));
      u16 _v128slot = GetStackTopSlotNumber(o);
      EmitSlotOffset(o, _v128slot);  // v128
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(Push(o, c_m3Type_i32, _v128slot));
      break;
    }
    case 26: { // i16x8_replace_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 8);
      _(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_replace_lane));
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // v128
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // scalar
      _(Pop(o));
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 27: { // i32x4_extract_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 4);
      _(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_extract_lane));
      u16 _v128slot = GetStackTopSlotNumber(o);
      EmitSlotOffset(o, _v128slot);  // v128
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(Push(o, c_m3Type_i32, _v128slot));
      break;
    }
    case 28: { // i32x4_replace_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 4);
      _(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_replace_lane));
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // v128
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // scalar
      _(Pop(o));
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 29: { // i64x2_extract_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 2);
      _(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_extract_lane));
      u16 _v128slot = GetStackTopSlotNumber(o);
      EmitSlotOffset(o, _v128slot);  // v128
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(Push(o, c_m3Type_i64, _v128slot));
      break;
    }
    case 30: { // i64x2_replace_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 2);
      _(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_replace_lane));
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // v128
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // scalar
      _(Pop(o));
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 31: { // f32x4_extract_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 4);
      _(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_extract_lane));
      u16 _v128slot = GetStackTopSlotNumber(o);
      EmitSlotOffset(o, _v128slot);  // v128
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(Push(o, c_m3Type_f32, _v128slot));
      break;
    }
    case 32: { // f32x4_replace_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 4);
      _(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_replace_lane));
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // v128
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // scalar
      _(Pop(o));
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 33: { // f64x2_extract_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 2);
      _(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_extract_lane));
      u16 _v128slot = GetStackTopSlotNumber(o);
      EmitSlotOffset(o, _v128slot);  // v128
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(Push(o, c_m3Type_f64, _v128slot));
      break;
    }
    case 34: { // f64x2_replace_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 2);
      _(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_replace_lane));
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // v128
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // scalar
      _(Pop(o));
      EmitConstant32(o, lane);
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 35: { // i8x16_eq
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_eq));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 36: { // i8x16_ne
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_ne));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 37: { // i8x16_lt_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_lt_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 38: { // i8x16_lt_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_lt_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 39: { // i8x16_gt_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_gt_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 40: { // i8x16_gt_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_gt_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 41: { // i8x16_le_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_le_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 42: { // i8x16_le_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_le_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 43: { // i8x16_ge_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_ge_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 44: { // i8x16_ge_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_ge_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 45: { // i16x8_eq
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_eq));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 46: { // i16x8_ne
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_ne));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 47: { // i16x8_lt_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_lt_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 48: { // i16x8_lt_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_lt_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 49: { // i16x8_gt_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_gt_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 50: { // i16x8_gt_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_gt_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 51: { // i16x8_le_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_le_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 52: { // i16x8_le_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_le_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 53: { // i16x8_ge_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_ge_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 54: { // i16x8_ge_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_ge_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 55: { // i32x4_eq
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_eq));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 56: { // i32x4_ne
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_ne));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 57: { // i32x4_lt_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_lt_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 58: { // i32x4_lt_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_lt_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 59: { // i32x4_gt_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_gt_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 60: { // i32x4_gt_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_gt_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 61: { // i32x4_le_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_le_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 62: { // i32x4_le_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_le_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 63: { // i32x4_ge_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_ge_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 64: { // i32x4_ge_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_ge_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 65: { // f32x4_eq
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_eq));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 66: { // f32x4_ne
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_ne));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 67: { // f32x4_lt
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_lt));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 68: { // f32x4_gt
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_gt));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 69: { // f32x4_le
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_le));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 70: { // f32x4_ge
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_ge));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 71: { // f64x2_eq
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_eq));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 72: { // f64x2_ne
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_ne));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 73: { // f64x2_lt
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_lt));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 74: { // f64x2_gt
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_gt));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 75: { // f64x2_le
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_le));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 76: { // f64x2_ge
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_ge));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 77: { // v128_not
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_not));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 78: { // v128_and
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_v128_and));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 79: { // v128_andnot
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_v128_andnot));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 80: { // v128_or
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_v128_or));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 81: { // v128_xor
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_v128_xor));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 82: { // v128_bitselect
_(EnsureStackInSlots(o, 3));
      _(EmitOp(o, op_simd_v128_bitselect));
      _(EmitSlotNumOfStackTopAndPop(o));  // mask
      _(EmitSlotNumOfStackTopAndPop(o));  // b
      _(EmitSlotNumOfStackTopAndPop(o));  // a
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 83: { // v128_any_true
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_any_true));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 84: { // v128_load8_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 16);
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v128_load8_lane));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // v128 (top of stack)
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // addr
      _(Pop(o));  // v128

      EmitConstant32(o, memoryOffset);    // offset
      EmitConstant32(o, lane);
      _(Pop(o));  // addr
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 85: { // v128_load16_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 8);
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v128_load16_lane));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // v128 (top of stack)
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // addr
      _(Pop(o));  // v128

      EmitConstant32(o, memoryOffset);    // offset
      EmitConstant32(o, lane);
      _(Pop(o));  // addr
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 86: { // v128_load32_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 4);
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v128_load32_lane));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // v128 (top of stack)
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // addr
      _(Pop(o));  // v128

      EmitConstant32(o, memoryOffset);    // offset
      EmitConstant32(o, lane);
      _(Pop(o));  // addr
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 87: { // v128_load64_lane
u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 2);
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v128_load64_lane));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // v128 (top of stack)
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // addr
      _(Pop(o));  // v128

      EmitConstant32(o, memoryOffset);    // offset
      EmitConstant32(o, lane);
      _(Pop(o));  // addr
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));      break;
    }
    case 88: { // v128_store8_lane
      u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 16);
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v128_store8_lane));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // v128 (top of stack)
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // addr
      _(Pop(o));  // v128

      EmitConstant32(o, memoryOffset);    // offset
      EmitConstant32(o, lane);
      _(Pop(o));  // addr
      break;
    }
    case 89: { // v128_store16_lane
      u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 8);
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v128_store16_lane));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // v128 (top of stack)
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // addr
      _(Pop(o));  // v128

      EmitConstant32(o, memoryOffset);    // offset
      EmitConstant32(o, lane);
      _(Pop(o));  // addr
      break;
    }
    case 90: { // v128_store32_lane
      u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 4);
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v128_store32_lane));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // v128 (top of stack)
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // addr
      _(Pop(o));  // v128

      EmitConstant32(o, memoryOffset);    // offset
      EmitConstant32(o, lane);
      _(Pop(o));  // addr
      break;
    }
    case 91: { // v128_store64_lane
      u8 lane; _(Read_u8(&lane, &o->wasm, o->wasmEnd));
      _throwif("invalid lane index", lane >= 2);
      _(SpillStackToSlots(o, 2));
      _(EmitOp(o, op_simd_v128_store64_lane));
      EmitSlotOffset(o, GetStackTopSlotNumber(o));  // v128 (top of stack)
      EmitSlotOffset(o, GetSlotForStackIndex(o, GetStackTopIndex(o) - 1));  // addr
      _(Pop(o));  // v128

      EmitConstant32(o, memoryOffset);    // offset
      EmitConstant32(o, lane);
      _(Pop(o));  // addr
      break;
    }
    case 92: { // v128_load32_zero
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load32_zero));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 93: { // v128_load64_zero
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_v128_load64_zero));
      _(EmitSlotNumOfStackTopAndPop(o));  // addr
      EmitConstant32(o, memoryOffset);    // offset
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 94: { // f32x4_demote_f64x2_zero
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_demote_f64x2_zero));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 95: { // f64x2_promote_low_f32x4_zero
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_promote_low_f32x4_zero));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 96: { // i8x16_abs
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i8x16_abs));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 97: { // i8x16_neg
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i8x16_neg));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 98: { // i8x16_popcnt
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i8x16_popcnt));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 99: { // i8x16_all_true
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i8x16_all_true));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 100: { // i8x16_bitmask
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i8x16_bitmask));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 101: { // i8x16_narrow_i16x8_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_narrow_i16x8_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 102: { // i8x16_narrow_i16x8_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_narrow_i16x8_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 103: { // f32x4_ceil
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_ceil));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 104: { // f32x4_floor
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_floor));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 105: { // f32x4_trunc
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_trunc));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 106: { // f32x4_nearest
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_nearest));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 107: { // i8x16_shl
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i8x16_shl));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 108: { // i8x16_shr_s
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i8x16_shr_s));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 109: { // i8x16_shr_u
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i8x16_shr_u));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 110: { // i8x16_add
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_add));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 111: { // i8x16_add_sat_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_add_sat_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 112: { // i8x16_add_sat_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_add_sat_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 113: { // i8x16_sub
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_sub));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 114: { // i8x16_sub_sat_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_sub_sat_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 115: { // i8x16_sub_sat_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_sub_sat_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 116: { // f64x2_ceil
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_ceil));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 117: { // f64x2_floor
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_floor));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 118: { // i8x16_min_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_min_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 119: { // i8x16_min_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_min_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 120: { // i8x16_max_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_max_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 121: { // i8x16_max_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_max_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 122: { // f64x2_trunc
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_trunc));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 123: { // i8x16_avgr_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i8x16_avgr_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 124: { // i16x8_extadd_pairwise_i8x16_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_extadd_pairwise_i8x16_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 125: { // i16x8_extadd_pairwise_i8x16_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_extadd_pairwise_i8x16_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 126: { // i32x4_extadd_pairwise_i16x8_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_extadd_pairwise_i16x8_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 127: { // i32x4_extadd_pairwise_i16x8_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_extadd_pairwise_i16x8_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 128: { // i16x8_abs
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_abs));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 129: { // i16x8_neg
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_neg));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 130: { // i16x8_q15mulr_sat_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_q15mulr_sat_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 131: { // i16x8_all_true
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_all_true));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 132: { // i16x8_bitmask
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_bitmask));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 133: { // i16x8_narrow_i32x4_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_narrow_i32x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 134: { // i16x8_narrow_i32x4_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_narrow_i32x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 135: { // i16x8_extend_low_i8x16_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_extend_low_i8x16_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 136: { // i16x8_extend_high_i8x16_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_extend_high_i8x16_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 137: { // i16x8_extend_low_i8x16_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_extend_low_i8x16_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 138: { // i16x8_extend_high_i8x16_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i16x8_extend_high_i8x16_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 139: { // i16x8_shl
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i16x8_shl));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 140: { // i16x8_shr_s
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i16x8_shr_s));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 141: { // i16x8_shr_u
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i16x8_shr_u));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 142: { // i16x8_add
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_add));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 143: { // i16x8_add_sat_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_add_sat_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 144: { // i16x8_add_sat_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_add_sat_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 145: { // i16x8_sub
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_sub));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 146: { // i16x8_sub_sat_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_sub_sat_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 147: { // i16x8_sub_sat_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_sub_sat_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 148: { // f64x2_nearest
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_nearest));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 149: { // i16x8_mul
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_mul));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 150: { // i16x8_min_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_min_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 151: { // i16x8_min_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_min_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 152: { // i16x8_max_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_max_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 153: { // i16x8_max_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_max_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 155: { // i16x8_avgr_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_avgr_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 156: { // i16x8_extmul_low_i8x16_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_extmul_low_i8x16_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 157: { // i16x8_extmul_high_i8x16_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_extmul_high_i8x16_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 158: { // i16x8_extmul_low_i8x16_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_extmul_low_i8x16_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 159: { // i16x8_extmul_high_i8x16_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i16x8_extmul_high_i8x16_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 160: { // i32x4_abs
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_abs));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 161: { // i32x4_neg
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_neg));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 163: { // i32x4_all_true
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_all_true));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 164: { // i32x4_bitmask
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_bitmask));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 167: { // i32x4_extend_low_i16x8_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_extend_low_i16x8_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 168: { // i32x4_extend_high_i16x8_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_extend_high_i16x8_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 169: { // i32x4_extend_low_i16x8_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_extend_low_i16x8_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 170: { // i32x4_extend_high_i16x8_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_extend_high_i16x8_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 171: { // i32x4_shl
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i32x4_shl));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 172: { // i32x4_shr_s
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i32x4_shr_s));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 173: { // i32x4_shr_u
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i32x4_shr_u));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 174: { // i32x4_add
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_add));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 177: { // i32x4_sub
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_sub));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 181: { // i32x4_mul
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_mul));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 182: { // i32x4_min_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_min_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 183: { // i32x4_min_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_min_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 184: { // i32x4_max_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_max_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 185: { // i32x4_max_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_max_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 186: { // i32x4_dot_i16x8_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_dot_i16x8_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 188: { // i32x4_extmul_low_i16x8_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_extmul_low_i16x8_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 189: { // i32x4_extmul_high_i16x8_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_extmul_high_i16x8_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 190: { // i32x4_extmul_low_i16x8_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_extmul_low_i16x8_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 191: { // i32x4_extmul_high_i16x8_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i32x4_extmul_high_i16x8_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 192: { // i64x2_abs
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_abs));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 193: { // i64x2_neg
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_neg));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 195: { // i64x2_all_true
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_all_true));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 196: { // i64x2_bitmask
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_bitmask));
      _(EmitSlotNumOfStackTopAndPop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_i32));
      break;
    }
    case 199: { // i64x2_extend_low_i32x4_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_extend_low_i32x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 200: { // i64x2_extend_high_i32x4_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_extend_high_i32x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 201: { // i64x2_extend_low_i32x4_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_extend_low_i32x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 202: { // i64x2_extend_high_i32x4_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i64x2_extend_high_i32x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 203: { // i64x2_shl
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i64x2_shl));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 204: { // i64x2_shr_s
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i64x2_shr_s));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 205: { // i64x2_shr_u
_(EnsureStackInSlots(o, 2));
      u16 _v128slot = GetSlotForStackIndex(o, GetStackTopIndex(o) - 1);
      u16 _shslot = GetSlotForStackIndex(o, GetStackTopIndex(o));
      _(EmitOp(o, op_simd_i64x2_shr_u));
      EmitSlotOffset(o, _shslot);  // shift count
      EmitSlotOffset(o, _v128slot);  // v128
      _(Pop(o));  // shift count
      _(Pop(o));  // v128
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 206: { // i64x2_add
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_add));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 209: { // i64x2_sub
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_sub));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 213: { // i64x2_mul
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_mul));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 214: { // i64x2_eq
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_eq));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 215: { // i64x2_ne
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_ne));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 216: { // i64x2_lt_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_lt_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 217: { // i64x2_gt_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_gt_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 218: { // i64x2_le_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_le_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 219: { // i64x2_ge_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_ge_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 220: { // i64x2_extmul_low_i32x4_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_extmul_low_i32x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 221: { // i64x2_extmul_high_i32x4_s
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_extmul_high_i32x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 222: { // i64x2_extmul_low_i32x4_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_extmul_low_i32x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 223: { // i64x2_extmul_high_i32x4_u
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_i64x2_extmul_high_i32x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 224: { // f32x4_abs
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_abs));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 225: { // f32x4_neg
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_neg));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 227: { // f32x4_sqrt
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_sqrt));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 228: { // f32x4_add
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_add));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 229: { // f32x4_sub
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_sub));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 230: { // f32x4_mul
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_mul));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 231: { // f32x4_div
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_div));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 232: { // f32x4_min
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_min));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 233: { // f32x4_max
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_max));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 234: { // f32x4_pmin
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_pmin));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 235: { // f32x4_pmax
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f32x4_pmax));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 236: { // f64x2_abs
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_abs));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 237: { // f64x2_neg
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_neg));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 239: { // f64x2_sqrt
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_sqrt));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 240: { // f64x2_add
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_add));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 241: { // f64x2_sub
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_sub));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 242: { // f64x2_mul
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_mul));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 243: { // f64x2_div
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_div));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 244: { // f64x2_min
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_min));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 245: { // f64x2_max
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_max));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 246: { // f64x2_pmin
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_pmin));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 247: { // f64x2_pmax
_(EnsureStackInSlots(o, 2));
      _(EmitOp(o, op_simd_f64x2_pmax));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 248: { // i32x4_trunc_sat_f32x4_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_trunc_sat_f32x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 249: { // i32x4_trunc_sat_f32x4_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_trunc_sat_f32x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 250: { // f32x4_convert_i32x4_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_convert_i32x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 251: { // f32x4_convert_i32x4_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f32x4_convert_i32x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 252: { // i32x4_trunc_sat_f64x2_s_zero
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_trunc_sat_f64x2_s_zero));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 253: { // i32x4_trunc_sat_f64x2_u_zero
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_i32x4_trunc_sat_f64x2_u_zero));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 254: { // f64x2_convert_low_i32x4_s
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_convert_low_i32x4_s));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    case 255: { // f64x2_convert_low_i32x4_u
_(EnsureStackInSlots(o, 1));
      _(EmitOp(o, op_simd_f64x2_convert_low_i32x4_u));
      _(EmitSlotNumOfStackTopAndPop(o));
      _(PushAllocatedSlotAndEmit(o, c_m3Type_v128));
      break;
    }
    default: _throw(m3Err_unknownOpcode);
  }
_catch:
  return result;
}

const M3OpInfo c_operationsFD[] = {M3OP("v128_load", 0, v_128, {op_simd_v128_load, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 0: v128_load [load]
M3OP("v128_load8x8_s", 0, v_128, {op_simd_v128_load8x8_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 1: v128_load8x8_s [load]
M3OP("v128_load8x8_u", 0, v_128, {op_simd_v128_load8x8_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 2: v128_load8x8_u [load]
M3OP("v128_load16x4_s", 0, v_128, {op_simd_v128_load16x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 3: v128_load16x4_s [load]
M3OP("v128_load16x4_u", 0, v_128, {op_simd_v128_load16x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 4: v128_load16x4_u [load]
M3OP("v128_load32x2_s", 0, v_128, {op_simd_v128_load32x2_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 5: v128_load32x2_s [load]
M3OP("v128_load32x2_u", 0, v_128, {op_simd_v128_load32x2_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 6: v128_load32x2_u [load]
M3OP("v128_load8_splat", 0, v_128, {op_simd_v128_load8_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 7: v128_load8_splat [binary]
M3OP("v128_load16_splat", 0, v_128, {op_simd_v128_load16_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 8: v128_load16_splat [binary]
M3OP("v128_load32_splat", 0, v_128, {op_simd_v128_load32_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 9: v128_load32_splat [binary]
M3OP("v128_load64_splat", 0, v_128, {op_simd_v128_load64_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 10: v128_load64_splat [binary]
M3OP("v128_store", 0, v_128, {op_simd_v128_store, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 11: v128_store [store]
M3OP("v128_const", 0, v_128, {op_Const128, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 12: v128_const [const]
M3OP("v8x16_shuffle", 0, v_128, {op_Const128, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 13: v8x16_shuffle [shuffle]
M3OP("v8x16_swizzle", 0, v_128, {op_simd_v8x16_swizzle, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 14: v8x16_swizzle [binary]
M3OP("i8x16_splat", 0, v_128, {op_simd_i8x16_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 15: i8x16_splat [splat]
M3OP("i16x8_splat", 0, v_128, {op_simd_i16x8_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 16: i16x8_splat [splat]
M3OP("i32x4_splat", 0, v_128, {op_simd_i32x4_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 17: i32x4_splat [splat]
M3OP("i64x2_splat", 0, v_128, {op_simd_i64x2_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 18: i64x2_splat [splat]
M3OP("f32x4_splat", 0, v_128, {op_simd_f32x4_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 19: f32x4_splat [splat]
M3OP("f64x2_splat", 0, v_128, {op_simd_f64x2_splat, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 20: f64x2_splat [splat]
M3OP("i8x16_extract_lane_s", 0, v_128, {op_simd_i8x16_extract_lane_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 21: i8x16_extract_lane_s [extract]
M3OP("i8x16_extract_lane_u", 0, v_128, {op_simd_i8x16_extract_lane_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 22: i8x16_extract_lane_u [extract]
M3OP("i8x16_replace_lane", 0, v_128, {op_simd_i8x16_replace_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 23: i8x16_replace_lane [replace]
M3OP("i16x8_extract_lane_s", 0, v_128, {op_simd_i16x8_extract_lane_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 24: i16x8_extract_lane_s [extract]
M3OP("i16x8_extract_lane_u", 0, v_128, {op_simd_i16x8_extract_lane_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 25: i16x8_extract_lane_u [extract]
M3OP("i16x8_replace_lane", 0, v_128, {op_simd_i16x8_replace_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 26: i16x8_replace_lane [replace]
M3OP("i32x4_extract_lane", 0, v_128, {op_simd_i32x4_extract_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 27: i32x4_extract_lane [extract]
M3OP("i32x4_replace_lane", 0, v_128, {op_simd_i32x4_replace_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 28: i32x4_replace_lane [replace]
M3OP("i64x2_extract_lane", 0, v_128, {op_simd_i64x2_extract_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 29: i64x2_extract_lane [extract]
M3OP("i64x2_replace_lane", 0, v_128, {op_simd_i64x2_replace_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 30: i64x2_replace_lane [replace]
M3OP("f32x4_extract_lane", 0, v_128, {op_simd_f32x4_extract_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 31: f32x4_extract_lane [extract]
M3OP("f32x4_replace_lane", 0, v_128, {op_simd_f32x4_replace_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 32: f32x4_replace_lane [replace]
M3OP("f64x2_extract_lane", 0, v_128, {op_simd_f64x2_extract_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 33: f64x2_extract_lane [extract]
M3OP("f64x2_replace_lane", 0, v_128, {op_simd_f64x2_replace_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 34: f64x2_replace_lane [replace]
M3OP("i8x16_eq", 0, v_128, {op_simd_i8x16_eq, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 35: i8x16_eq [binary]
M3OP("i8x16_ne", 0, v_128, {op_simd_i8x16_ne, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 36: i8x16_ne [binary]
M3OP("i8x16_lt_s", 0, v_128, {op_simd_i8x16_lt_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 37: i8x16_lt_s [binary]
M3OP("i8x16_lt_u", 0, v_128, {op_simd_i8x16_lt_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 38: i8x16_lt_u [binary]
M3OP("i8x16_gt_s", 0, v_128, {op_simd_i8x16_gt_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 39: i8x16_gt_s [binary]
M3OP("i8x16_gt_u", 0, v_128, {op_simd_i8x16_gt_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 40: i8x16_gt_u [binary]
M3OP("i8x16_le_s", 0, v_128, {op_simd_i8x16_le_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 41: i8x16_le_s [binary]
M3OP("i8x16_le_u", 0, v_128, {op_simd_i8x16_le_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 42: i8x16_le_u [binary]
M3OP("i8x16_ge_s", 0, v_128, {op_simd_i8x16_ge_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 43: i8x16_ge_s [binary]
M3OP("i8x16_ge_u", 0, v_128, {op_simd_i8x16_ge_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 44: i8x16_ge_u [binary]
M3OP("i16x8_eq", 0, v_128, {op_simd_i16x8_eq, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 45: i16x8_eq [binary]
M3OP("i16x8_ne", 0, v_128, {op_simd_i16x8_ne, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 46: i16x8_ne [binary]
M3OP("i16x8_lt_s", 0, v_128, {op_simd_i16x8_lt_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 47: i16x8_lt_s [binary]
M3OP("i16x8_lt_u", 0, v_128, {op_simd_i16x8_lt_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 48: i16x8_lt_u [binary]
M3OP("i16x8_gt_s", 0, v_128, {op_simd_i16x8_gt_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 49: i16x8_gt_s [binary]
M3OP("i16x8_gt_u", 0, v_128, {op_simd_i16x8_gt_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 50: i16x8_gt_u [binary]
M3OP("i16x8_le_s", 0, v_128, {op_simd_i16x8_le_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 51: i16x8_le_s [binary]
M3OP("i16x8_le_u", 0, v_128, {op_simd_i16x8_le_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 52: i16x8_le_u [binary]
M3OP("i16x8_ge_s", 0, v_128, {op_simd_i16x8_ge_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 53: i16x8_ge_s [binary]
M3OP("i16x8_ge_u", 0, v_128, {op_simd_i16x8_ge_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 54: i16x8_ge_u [binary]
M3OP("i32x4_eq", 0, v_128, {op_simd_i32x4_eq, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 55: i32x4_eq [binary]
M3OP("i32x4_ne", 0, v_128, {op_simd_i32x4_ne, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 56: i32x4_ne [binary]
M3OP("i32x4_lt_s", 0, v_128, {op_simd_i32x4_lt_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 57: i32x4_lt_s [binary]
M3OP("i32x4_lt_u", 0, v_128, {op_simd_i32x4_lt_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 58: i32x4_lt_u [binary]
M3OP("i32x4_gt_s", 0, v_128, {op_simd_i32x4_gt_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 59: i32x4_gt_s [binary]
M3OP("i32x4_gt_u", 0, v_128, {op_simd_i32x4_gt_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 60: i32x4_gt_u [binary]
M3OP("i32x4_le_s", 0, v_128, {op_simd_i32x4_le_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 61: i32x4_le_s [binary]
M3OP("i32x4_le_u", 0, v_128, {op_simd_i32x4_le_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 62: i32x4_le_u [binary]
M3OP("i32x4_ge_s", 0, v_128, {op_simd_i32x4_ge_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 63: i32x4_ge_s [binary]
M3OP("i32x4_ge_u", 0, v_128, {op_simd_i32x4_ge_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 64: i32x4_ge_u [binary]
M3OP("f32x4_eq", 0, v_128, {op_simd_f32x4_eq, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 65: f32x4_eq [binary]
M3OP("f32x4_ne", 0, v_128, {op_simd_f32x4_ne, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 66: f32x4_ne [binary]
M3OP("f32x4_lt", 0, v_128, {op_simd_f32x4_lt, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 67: f32x4_lt [binary]
M3OP("f32x4_gt", 0, v_128, {op_simd_f32x4_gt, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 68: f32x4_gt [binary]
M3OP("f32x4_le", 0, v_128, {op_simd_f32x4_le, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 69: f32x4_le [binary]
M3OP("f32x4_ge", 0, v_128, {op_simd_f32x4_ge, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 70: f32x4_ge [binary]
M3OP("f64x2_eq", 0, v_128, {op_simd_f64x2_eq, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 71: f64x2_eq [binary]
M3OP("f64x2_ne", 0, v_128, {op_simd_f64x2_ne, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 72: f64x2_ne [binary]
M3OP("f64x2_lt", 0, v_128, {op_simd_f64x2_lt, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 73: f64x2_lt [binary]
M3OP("f64x2_gt", 0, v_128, {op_simd_f64x2_gt, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 74: f64x2_gt [binary]
M3OP("f64x2_le", 0, v_128, {op_simd_f64x2_le, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 75: f64x2_le [binary]
M3OP("f64x2_ge", 0, v_128, {op_simd_f64x2_ge, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 76: f64x2_ge [binary]
M3OP("v128_not", 0, v_128, {op_simd_v128_not, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 77: v128_not [unary]
M3OP("v128_and", 0, v_128, {op_simd_v128_and, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 78: v128_and [binary]
M3OP("v128_andnot", 0, v_128, {op_simd_v128_andnot, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 79: v128_andnot [binary]
M3OP("v128_or", 0, v_128, {op_simd_v128_or, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 80: v128_or [binary]
M3OP("v128_xor", 0, v_128, {op_simd_v128_xor, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 81: v128_xor [binary]
M3OP("v128_bitselect", 0, v_128, {op_simd_v128_bitselect, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 82: v128_bitselect [binary]
M3OP("v128_any_true", 0, v_128, {op_simd_v128_any_true, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 83: v128_any_true [reduce]
M3OP("v128_load8_lane", 0, v_128, {op_simd_v128_load8_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 84: v128_load8_lane [load_lane]
M3OP("v128_load16_lane", 0, v_128, {op_simd_v128_load16_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 85: v128_load16_lane [load_lane]
M3OP("v128_load32_lane", 0, v_128, {op_simd_v128_load32_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 86: v128_load32_lane [load_lane]
M3OP("v128_load64_lane", 0, v_128, {op_simd_v128_load64_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 87: v128_load64_lane [load_lane]
M3OP("v128_store8_lane", 0, v_128, {op_simd_v128_store8_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 88: v128_store8_lane [store_lane]
M3OP("v128_store16_lane", 0, v_128, {op_simd_v128_store16_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 89: v128_store16_lane [store_lane]
M3OP("v128_store32_lane", 0, v_128, {op_simd_v128_store32_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 90: v128_store32_lane [store_lane]
M3OP("v128_store64_lane", 0, v_128, {op_simd_v128_store64_lane, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 91: v128_store64_lane [store_lane]
M3OP("v128_load32_zero", 0, v_128, {op_simd_v128_load32_zero, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 92: v128_load32_zero [load]
M3OP("v128_load64_zero", 0, v_128, {op_simd_v128_load64_zero, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 93: v128_load64_zero [load]
M3OP("f32x4_demote_f64x2_zero", 0, v_128, {op_simd_f32x4_demote_f64x2_zero, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 94: f32x4_demote_f64x2_zero [unary]
M3OP("f64x2_promote_low_f32x4_zero", 0, v_128, {op_simd_f64x2_promote_low_f32x4_zero, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 95: f64x2_promote_low_f32x4_zero [unary]
M3OP("i8x16_abs", 0, v_128, {op_simd_i8x16_abs, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 96: i8x16_abs [unary]
M3OP("i8x16_neg", 0, v_128, {op_simd_i8x16_neg, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 97: i8x16_neg [unary]
M3OP("i8x16_popcnt", 0, v_128, {op_simd_i8x16_popcnt, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 98: i8x16_popcnt [unary]
M3OP("i8x16_all_true", 0, v_128, {op_simd_i8x16_all_true, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 99: i8x16_all_true [reduce]
M3OP("i8x16_bitmask", 0, v_128, {op_simd_i8x16_bitmask, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 100: i8x16_bitmask [reduce]
M3OP("i8x16_narrow_i16x8_s", 0, v_128, {op_simd_i8x16_narrow_i16x8_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 101: i8x16_narrow_i16x8_s [binary]
M3OP("i8x16_narrow_i16x8_u", 0, v_128, {op_simd_i8x16_narrow_i16x8_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 102: i8x16_narrow_i16x8_u [binary]
M3OP("f32x4_ceil", 0, v_128, {op_simd_f32x4_ceil, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 103: f32x4_ceil [unary]
M3OP("f32x4_floor", 0, v_128, {op_simd_f32x4_floor, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 104: f32x4_floor [unary]
M3OP("f32x4_trunc", 0, v_128, {op_simd_f32x4_trunc, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 105: f32x4_trunc [unary]
M3OP("f32x4_nearest", 0, v_128, {op_simd_f32x4_nearest, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 106: f32x4_nearest [unary]
M3OP("i8x16_shl", 0, v_128, {op_simd_i8x16_shl, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 107: i8x16_shl [shift]
M3OP("i8x16_shr_s", 0, v_128, {op_simd_i8x16_shr_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 108: i8x16_shr_s [shift]
M3OP("i8x16_shr_u", 0, v_128, {op_simd_i8x16_shr_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 109: i8x16_shr_u [shift]
M3OP("i8x16_add", 0, v_128, {op_simd_i8x16_add, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 110: i8x16_add [binary]
M3OP("i8x16_add_sat_s", 0, v_128, {op_simd_i8x16_add_sat_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 111: i8x16_add_sat_s [binary]
M3OP("i8x16_add_sat_u", 0, v_128, {op_simd_i8x16_add_sat_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 112: i8x16_add_sat_u [binary]
M3OP("i8x16_sub", 0, v_128, {op_simd_i8x16_sub, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 113: i8x16_sub [binary]
M3OP("i8x16_sub_sat_s", 0, v_128, {op_simd_i8x16_sub_sat_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 114: i8x16_sub_sat_s [binary]
M3OP("i8x16_sub_sat_u", 0, v_128, {op_simd_i8x16_sub_sat_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 115: i8x16_sub_sat_u [binary]
M3OP("f64x2_ceil", 0, v_128, {op_simd_f64x2_ceil, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 116: f64x2_ceil [unary]
M3OP("f64x2_floor", 0, v_128, {op_simd_f64x2_floor, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 117: f64x2_floor [unary]
M3OP("i8x16_min_s", 0, v_128, {op_simd_i8x16_min_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 118: i8x16_min_s [binary]
M3OP("i8x16_min_u", 0, v_128, {op_simd_i8x16_min_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 119: i8x16_min_u [binary]
M3OP("i8x16_max_s", 0, v_128, {op_simd_i8x16_max_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 120: i8x16_max_s [binary]
M3OP("i8x16_max_u", 0, v_128, {op_simd_i8x16_max_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 121: i8x16_max_u [binary]
M3OP("f64x2_trunc", 0, v_128, {op_simd_f64x2_trunc, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 122: f64x2_trunc [unary]
M3OP("i8x16_avgr_u", 0, v_128, {op_simd_i8x16_avgr_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 123: i8x16_avgr_u [binary]
M3OP("i16x8_extadd_pairwise_i8x16_s", 0, v_128, {op_simd_i16x8_extadd_pairwise_i8x16_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 124: i16x8_extadd_pairwise_i8x16_s [unary]
M3OP("i16x8_extadd_pairwise_i8x16_u", 0, v_128, {op_simd_i16x8_extadd_pairwise_i8x16_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 125: i16x8_extadd_pairwise_i8x16_u [unary]
M3OP("i32x4_extadd_pairwise_i16x8_s", 0, v_128, {op_simd_i32x4_extadd_pairwise_i16x8_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 126: i32x4_extadd_pairwise_i16x8_s [unary]
M3OP("i32x4_extadd_pairwise_i16x8_u", 0, v_128, {op_simd_i32x4_extadd_pairwise_i16x8_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 127: i32x4_extadd_pairwise_i16x8_u [unary]
M3OP("i16x8_abs", 0, v_128, {op_simd_i16x8_abs, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 128: i16x8_abs [unary]
M3OP("i16x8_neg", 0, v_128, {op_simd_i16x8_neg, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 129: i16x8_neg [unary]
M3OP("i16x8_q15mulr_sat_s", 0, v_128, {op_simd_i16x8_q15mulr_sat_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 130: i16x8_q15mulr_sat_s [binary]
M3OP("i16x8_all_true", 0, v_128, {op_simd_i16x8_all_true, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 131: i16x8_all_true [reduce]
M3OP("i16x8_bitmask", 0, v_128, {op_simd_i16x8_bitmask, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 132: i16x8_bitmask [reduce]
M3OP("i16x8_narrow_i32x4_s", 0, v_128, {op_simd_i16x8_narrow_i32x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 133: i16x8_narrow_i32x4_s [binary]
M3OP("i16x8_narrow_i32x4_u", 0, v_128, {op_simd_i16x8_narrow_i32x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 134: i16x8_narrow_i32x4_u [binary]
M3OP("i16x8_extend_low_i8x16_s", 0, v_128, {op_simd_i16x8_extend_low_i8x16_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 135: i16x8_extend_low_i8x16_s [unary]
M3OP("i16x8_extend_high_i8x16_s", 0, v_128, {op_simd_i16x8_extend_high_i8x16_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 136: i16x8_extend_high_i8x16_s [unary]
M3OP("i16x8_extend_low_i8x16_u", 0, v_128, {op_simd_i16x8_extend_low_i8x16_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 137: i16x8_extend_low_i8x16_u [unary]
M3OP("i16x8_extend_high_i8x16_u", 0, v_128, {op_simd_i16x8_extend_high_i8x16_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 138: i16x8_extend_high_i8x16_u [unary]
M3OP("i16x8_shl", 0, v_128, {op_simd_i16x8_shl, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 139: i16x8_shl [shift]
M3OP("i16x8_shr_s", 0, v_128, {op_simd_i16x8_shr_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 140: i16x8_shr_s [shift]
M3OP("i16x8_shr_u", 0, v_128, {op_simd_i16x8_shr_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 141: i16x8_shr_u [shift]
M3OP("i16x8_add", 0, v_128, {op_simd_i16x8_add, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 142: i16x8_add [binary]
M3OP("i16x8_add_sat_s", 0, v_128, {op_simd_i16x8_add_sat_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 143: i16x8_add_sat_s [binary]
M3OP("i16x8_add_sat_u", 0, v_128, {op_simd_i16x8_add_sat_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 144: i16x8_add_sat_u [binary]
M3OP("i16x8_sub", 0, v_128, {op_simd_i16x8_sub, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 145: i16x8_sub [binary]
M3OP("i16x8_sub_sat_s", 0, v_128, {op_simd_i16x8_sub_sat_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 146: i16x8_sub_sat_s [binary]
M3OP("i16x8_sub_sat_u", 0, v_128, {op_simd_i16x8_sub_sat_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 147: i16x8_sub_sat_u [binary]
M3OP("f64x2_nearest", 0, v_128, {op_simd_f64x2_nearest, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 148: f64x2_nearest [unary]
M3OP("i16x8_mul", 0, v_128, {op_simd_i16x8_mul, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 149: i16x8_mul [binary]
M3OP("i16x8_min_s", 0, v_128, {op_simd_i16x8_min_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 150: i16x8_min_s [binary]
M3OP("i16x8_min_u", 0, v_128, {op_simd_i16x8_min_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 151: i16x8_min_u [binary]
M3OP("i16x8_max_s", 0, v_128, {op_simd_i16x8_max_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 152: i16x8_max_s [binary]
M3OP("i16x8_max_u", 0, v_128, {op_simd_i16x8_max_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 153: i16x8_max_u [binary]
M3OP_RESERVED,
M3OP("i16x8_avgr_u", 0, v_128, {op_simd_i16x8_avgr_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 155: i16x8_avgr_u [binary]
M3OP("i16x8_extmul_low_i8x16_s", 0, v_128, {op_simd_i16x8_extmul_low_i8x16_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 156: i16x8_extmul_low_i8x16_s [binary]
M3OP("i16x8_extmul_high_i8x16_s", 0, v_128, {op_simd_i16x8_extmul_high_i8x16_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 157: i16x8_extmul_high_i8x16_s [binary]
M3OP("i16x8_extmul_low_i8x16_u", 0, v_128, {op_simd_i16x8_extmul_low_i8x16_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 158: i16x8_extmul_low_i8x16_u [binary]
M3OP("i16x8_extmul_high_i8x16_u", 0, v_128, {op_simd_i16x8_extmul_high_i8x16_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 159: i16x8_extmul_high_i8x16_u [binary]
M3OP("i32x4_abs", 0, v_128, {op_simd_i32x4_abs, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 160: i32x4_abs [unary]
M3OP("i32x4_neg", 0, v_128, {op_simd_i32x4_neg, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 161: i32x4_neg [unary]
M3OP_RESERVED,
M3OP("i32x4_all_true", 0, v_128, {op_simd_i32x4_all_true, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 163: i32x4_all_true [reduce]
M3OP("i32x4_bitmask", 0, v_128, {op_simd_i32x4_bitmask, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 164: i32x4_bitmask [reduce]
M3OP_RESERVED,
M3OP_RESERVED,
M3OP("i32x4_extend_low_i16x8_s", 0, v_128, {op_simd_i32x4_extend_low_i16x8_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 167: i32x4_extend_low_i16x8_s [unary]
M3OP("i32x4_extend_high_i16x8_s", 0, v_128, {op_simd_i32x4_extend_high_i16x8_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 168: i32x4_extend_high_i16x8_s [unary]
M3OP("i32x4_extend_low_i16x8_u", 0, v_128, {op_simd_i32x4_extend_low_i16x8_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 169: i32x4_extend_low_i16x8_u [unary]
M3OP("i32x4_extend_high_i16x8_u", 0, v_128, {op_simd_i32x4_extend_high_i16x8_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 170: i32x4_extend_high_i16x8_u [unary]
M3OP("i32x4_shl", 0, v_128, {op_simd_i32x4_shl, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 171: i32x4_shl [shift]
M3OP("i32x4_shr_s", 0, v_128, {op_simd_i32x4_shr_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 172: i32x4_shr_s [shift]
M3OP("i32x4_shr_u", 0, v_128, {op_simd_i32x4_shr_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 173: i32x4_shr_u [shift]
M3OP("i32x4_add", 0, v_128, {op_simd_i32x4_add, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 174: i32x4_add [binary]
M3OP_RESERVED,
M3OP_RESERVED,
M3OP("i32x4_sub", 0, v_128, {op_simd_i32x4_sub, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 177: i32x4_sub [binary]
M3OP_RESERVED,
M3OP_RESERVED,
M3OP_RESERVED,
M3OP("i32x4_mul", 0, v_128, {op_simd_i32x4_mul, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 181: i32x4_mul [binary]
M3OP("i32x4_min_s", 0, v_128, {op_simd_i32x4_min_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 182: i32x4_min_s [binary]
M3OP("i32x4_min_u", 0, v_128, {op_simd_i32x4_min_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 183: i32x4_min_u [binary]
M3OP("i32x4_max_s", 0, v_128, {op_simd_i32x4_max_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 184: i32x4_max_s [binary]
M3OP("i32x4_max_u", 0, v_128, {op_simd_i32x4_max_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 185: i32x4_max_u [binary]
M3OP("i32x4_dot_i16x8_s", 0, v_128, {op_simd_i32x4_dot_i16x8_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 186: i32x4_dot_i16x8_s [binary]
M3OP_RESERVED,
M3OP("i32x4_extmul_low_i16x8_s", 0, v_128, {op_simd_i32x4_extmul_low_i16x8_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 188: i32x4_extmul_low_i16x8_s [binary]
M3OP("i32x4_extmul_high_i16x8_s", 0, v_128, {op_simd_i32x4_extmul_high_i16x8_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 189: i32x4_extmul_high_i16x8_s [binary]
M3OP("i32x4_extmul_low_i16x8_u", 0, v_128, {op_simd_i32x4_extmul_low_i16x8_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 190: i32x4_extmul_low_i16x8_u [binary]
M3OP("i32x4_extmul_high_i16x8_u", 0, v_128, {op_simd_i32x4_extmul_high_i16x8_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 191: i32x4_extmul_high_i16x8_u [binary]
M3OP("i64x2_abs", 0, v_128, {op_simd_i64x2_abs, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 192: i64x2_abs [unary]
M3OP("i64x2_neg", 0, v_128, {op_simd_i64x2_neg, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 193: i64x2_neg [unary]
M3OP_RESERVED,
M3OP("i64x2_all_true", 0, v_128, {op_simd_i64x2_all_true, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 195: i64x2_all_true [reduce]
M3OP("i64x2_bitmask", 0, v_128, {op_simd_i64x2_bitmask, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 196: i64x2_bitmask [reduce]
M3OP_RESERVED,
M3OP_RESERVED,
M3OP("i64x2_extend_low_i32x4_s", 0, v_128, {op_simd_i64x2_extend_low_i32x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 199: i64x2_extend_low_i32x4_s [unary]
M3OP("i64x2_extend_high_i32x4_s", 0, v_128, {op_simd_i64x2_extend_high_i32x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 200: i64x2_extend_high_i32x4_s [unary]
M3OP("i64x2_extend_low_i32x4_u", 0, v_128, {op_simd_i64x2_extend_low_i32x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 201: i64x2_extend_low_i32x4_u [unary]
M3OP("i64x2_extend_high_i32x4_u", 0, v_128, {op_simd_i64x2_extend_high_i32x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 202: i64x2_extend_high_i32x4_u [unary]
M3OP("i64x2_shl", 0, v_128, {op_simd_i64x2_shl, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 203: i64x2_shl [shift]
M3OP("i64x2_shr_s", 0, v_128, {op_simd_i64x2_shr_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 204: i64x2_shr_s [shift]
M3OP("i64x2_shr_u", 0, v_128, {op_simd_i64x2_shr_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 205: i64x2_shr_u [shift]
M3OP("i64x2_add", 0, v_128, {op_simd_i64x2_add, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 206: i64x2_add [binary]
M3OP_RESERVED,
M3OP_RESERVED,
M3OP("i64x2_sub", 0, v_128, {op_simd_i64x2_sub, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 209: i64x2_sub [binary]
M3OP_RESERVED,
M3OP_RESERVED,
M3OP_RESERVED,
M3OP("i64x2_mul", 0, v_128, {op_simd_i64x2_mul, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 213: i64x2_mul [binary]
M3OP("i64x2_eq", 0, v_128, {op_simd_i64x2_eq, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 214: i64x2_eq [binary]
M3OP("i64x2_ne", 0, v_128, {op_simd_i64x2_ne, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 215: i64x2_ne [binary]
M3OP("i64x2_lt_s", 0, v_128, {op_simd_i64x2_lt_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 216: i64x2_lt_s [binary]
M3OP("i64x2_gt_s", 0, v_128, {op_simd_i64x2_gt_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 217: i64x2_gt_s [binary]
M3OP("i64x2_le_s", 0, v_128, {op_simd_i64x2_le_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 218: i64x2_le_s [binary]
M3OP("i64x2_ge_s", 0, v_128, {op_simd_i64x2_ge_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 219: i64x2_ge_s [binary]
M3OP("i64x2_extmul_low_i32x4_s", 0, v_128, {op_simd_i64x2_extmul_low_i32x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 220: i64x2_extmul_low_i32x4_s [binary]
M3OP("i64x2_extmul_high_i32x4_s", 0, v_128, {op_simd_i64x2_extmul_high_i32x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 221: i64x2_extmul_high_i32x4_s [binary]
M3OP("i64x2_extmul_low_i32x4_u", 0, v_128, {op_simd_i64x2_extmul_low_i32x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 222: i64x2_extmul_low_i32x4_u [binary]
M3OP("i64x2_extmul_high_i32x4_u", 0, v_128, {op_simd_i64x2_extmul_high_i32x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 223: i64x2_extmul_high_i32x4_u [binary]
M3OP("f32x4_abs", 0, v_128, {op_simd_f32x4_abs, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 224: f32x4_abs [unary]
M3OP("f32x4_neg", 0, v_128, {op_simd_f32x4_neg, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 225: f32x4_neg [unary]
M3OP_RESERVED,
M3OP("f32x4_sqrt", 0, v_128, {op_simd_f32x4_sqrt, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 227: f32x4_sqrt [unary]
M3OP("f32x4_add", 0, v_128, {op_simd_f32x4_add, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 228: f32x4_add [binary]
M3OP("f32x4_sub", 0, v_128, {op_simd_f32x4_sub, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 229: f32x4_sub [binary]
M3OP("f32x4_mul", 0, v_128, {op_simd_f32x4_mul, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 230: f32x4_mul [binary]
M3OP("f32x4_div", 0, v_128, {op_simd_f32x4_div, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 231: f32x4_div [binary]
M3OP("f32x4_min", 0, v_128, {op_simd_f32x4_min, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 232: f32x4_min [binary]
M3OP("f32x4_max", 0, v_128, {op_simd_f32x4_max, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 233: f32x4_max [binary]
M3OP("f32x4_pmin", 0, v_128, {op_simd_f32x4_pmin, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 234: f32x4_pmin [binary]
M3OP("f32x4_pmax", 0, v_128, {op_simd_f32x4_pmax, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 235: f32x4_pmax [binary]
M3OP("f64x2_abs", 0, v_128, {op_simd_f64x2_abs, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 236: f64x2_abs [unary]
M3OP("f64x2_neg", 0, v_128, {op_simd_f64x2_neg, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 237: f64x2_neg [unary]
M3OP_RESERVED,
M3OP("f64x2_sqrt", 0, v_128, {op_simd_f64x2_sqrt, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 239: f64x2_sqrt [unary]
M3OP("f64x2_add", 0, v_128, {op_simd_f64x2_add, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 240: f64x2_add [binary]
M3OP("f64x2_sub", 0, v_128, {op_simd_f64x2_sub, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 241: f64x2_sub [binary]
M3OP("f64x2_mul", 0, v_128, {op_simd_f64x2_mul, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 242: f64x2_mul [binary]
M3OP("f64x2_div", 0, v_128, {op_simd_f64x2_div, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 243: f64x2_div [binary]
M3OP("f64x2_min", 0, v_128, {op_simd_f64x2_min, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 244: f64x2_min [binary]
M3OP("f64x2_max", 0, v_128, {op_simd_f64x2_max, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 245: f64x2_max [binary]
M3OP("f64x2_pmin", 0, v_128, {op_simd_f64x2_pmin, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 246: f64x2_pmin [binary]
M3OP("f64x2_pmax", 0, v_128, {op_simd_f64x2_pmax, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 247: f64x2_pmax [binary]
M3OP("i32x4_trunc_sat_f32x4_s", 0, v_128, {op_simd_i32x4_trunc_sat_f32x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 248: i32x4_trunc_sat_f32x4_s [unary]
M3OP("i32x4_trunc_sat_f32x4_u", 0, v_128, {op_simd_i32x4_trunc_sat_f32x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 249: i32x4_trunc_sat_f32x4_u [unary]
M3OP("f32x4_convert_i32x4_s", 0, v_128, {op_simd_f32x4_convert_i32x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 250: f32x4_convert_i32x4_s [unary]
M3OP("f32x4_convert_i32x4_u", 0, v_128, {op_simd_f32x4_convert_i32x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 251: f32x4_convert_i32x4_u [unary]
M3OP("i32x4_trunc_sat_f64x2_s_zero", 0, v_128, {op_simd_i32x4_trunc_sat_f64x2_s_zero, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 252: i32x4_trunc_sat_f64x2_s_zero [unary]
M3OP("i32x4_trunc_sat_f64x2_u_zero", 0, v_128, {op_simd_i32x4_trunc_sat_f64x2_u_zero, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 253: i32x4_trunc_sat_f64x2_u_zero [unary]
M3OP("f64x2_convert_low_i32x4_s", 0, v_128, {op_simd_f64x2_convert_low_i32x4_s, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 254: f64x2_convert_low_i32x4_s [unary]
M3OP("f64x2_convert_low_i32x4_u", 0, v_128, {op_simd_f64x2_convert_low_i32x4_u, NULL, NULL, NULL}, Compile_SIMD), // 0xFD 255: f64x2_convert_low_i32x4_u [unary]
};

#endif // m3_simd_compile_h
