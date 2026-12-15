// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Generated from the YAPSPD chapter 11 command table (sec 11.5) plus names for 0x87-0x8E (light spot params) and 0xC1.
// Gap opcodes (empty names) are the ones no source defines; the decoder traps them loudly.
// 2.0 (lane CORE, UCES00422), evidence in
//  0xF0-0xF9 X2 Y2 Z2 S2 T2 Q2 RGB2 AP2 F2 I2: names from uOFW include/ge_user.h. uOFW kd/ge/ge.c save_regs (firmware table at 0x66B4) lists
//    0xF0-0xF6, 0xF8, 0xF9 as saved registers that sceGeInit resets by writing them with argument 0. The decoder records them in reg[]; argument 0
//    is that reset state; a nonzero argument has no implemented meaning and stays a loud, counted unsupported record (ge_decoder.c).
//  0xFF FILL_FF: outside the GE command register file (uOFW sceGeGetCmd / sceGeSetCmd reject index >= 0xFF; not in save_regs), so it has no state
//    to set. Ridge Racer 2 code at 0x0882a900 / 0x0882a96c fills each 8-word CLUT call block with FF000000 x3 between CLOAD and RET. FF000000 is
//    counted in cmd_hist with no record; 0xFF with a nonzero argument stays a loud unsupported record.
#include "nimbus_ge_decoder.h"
static const char* const kNames[256] = {
  "NOP", "VADDR", "IADDR", "", "PRIM", "BEZIER", "SPLINE", "BBOX",
  "JUMP", "BJUMP", "CALL", "RET", "END", "", "SIGNAL", "FINISH",
  "BASE", "", "VTYPE", "OFFSETADDR", "ORIGIN", "REGION1", "REGION2", "LTE",
  "LTE0", "LTE1", "LTE2", "LTE3", "CPE", "BCE", "TME", "FGE",
  "DTE", "ABE", "ATE", "ZTE", "STE", "AAE", "PCE", "CTE",
  "LOE", "", "BOFS", "BONE", "MW0", "MW1", "MW2", "MW3",
  "MW4", "MW5", "MW6", "MW7", "", "", "PSUB", "PPRIM",
  "PFACE", "", "WMS", "WORLD", "VMS", "VIEW", "PMS", "PROJ",
  "TMS", "TMATRIX", "XSCALE", "YSCALE", "ZSCALE", "XPOS", "YPOS", "ZPOS",
  "USCALE", "VSCALE", "UOFFSET", "VOFFSET", "OFFSETX", "OFFSETY", "", "",
  "SHADE", "RNORM", "", "CMAT", "EMC", "AMC", "DMC", "SMC",
  "AMA", "", "", "SPOW", "ALC", "ALA", "LMODE", "LT0",
  "LT1", "LT2", "LT3", "LXP0", "LYP0", "LZP0", "LXP1", "LYP1",
  "LZP1", "LXP2", "LYP2", "LZP2", "LXP3", "LYP3", "LZP3", "LXD0",
  "LYD0", "LZD0", "LXD1", "LYD1", "LZD1", "LXD2", "LYD2", "LZD2",
  "LXD3", "LYD3", "LZD3", "LCA0", "LLA0", "LQA0", "LCA1", "LLA1",
  "LQA1", "LCA2", "LLA2", "LQA2", "LCA3", "LLA3", "LQA3", "LKS0",
  "LKS1", "LKS2", "LKS3", "LKO0", "LKO1", "LKO2", "LKO3", "ALC0",
  "DLC0", "SLC0", "ALC1", "DLC1", "SLC1", "ALC2", "DLC2", "SLC2",
  "ALC3", "DLC3", "SLC3", "FFACE", "FBP", "FBW", "ZBP", "ZBW",
  "TBP0", "TBP1", "TBP2", "TBP3", "TBP4", "TBP5", "TBP6", "TBP7",
  "TBW0", "TBW1", "TBW2", "TBW3", "TBW4", "TBW5", "TBW6", "TBW7",
  "CBP", "CBPH", "TRXSBP", "TRXSBW", "TRXDBP", "TRXDBW", "", "",
  "TSIZE0", "TSIZE1", "TSIZE2", "TSIZE3", "TSIZE4", "TSIZE5", "TSIZE6", "TSIZE7",
  "TMAP", "TEMM", "TMODE", "TPSM", "CLOAD", "CMODE", "TFLT", "TWRAP",
  "TBIAS", "TFUNC", "TEC", "TFLUSH", "TSYNC", "FFAR", "FDIST", "FCOL",
  "TSLOPE", "", "PSM", "CLEAR", "SCISSOR1", "SCISSOR2", "NEARZ", "FARZ",
  "CTST", "CREF", "CMSK", "ATST", "STST", "SOP", "ZTST", "ALPHA",
  "SFIX", "DFIX", "DTH0", "DTH1", "DTH2", "DTH3", "LOP", "ZMSK",
  "PMSKC", "PMSKA", "TRXKICK", "TRXSPOS", "TRXDPOS", "", "TRXSIZE", "",
  "X2", "Y2", "Z2", "S2", "T2", "Q2", "RGB2", "AP2",
  "F2", "I2", "", "", "", "", "", "FILL_FF",
};
const char* nge_op_name(unsigned op) { return op < 256 && kNames[op][0] ? kNames[op] : "?"; }
int nge_op_known(unsigned op) { return op < 256 && kNames[op][0] != 0; }
