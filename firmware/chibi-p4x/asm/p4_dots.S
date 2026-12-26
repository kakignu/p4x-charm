// void p4_dots_s8(const int8_t* x, const int8_t* w, int32_t* out, int count);
// out[b] = x[32b..32b+32] と w[32b..32b+32] の符号付き 8 ビットの内積（count >= 1）。
// x, w は 16 バイト境界にあること（境界にないと PIE は黙って手前の境界から読む）。
// ESP32-P4 rev 3.0 以降の PIE 命令 (xespv 2.2)。q0, q1 と XACC を壊す。
// IDF v5.5.4 はタスク切り替えで q3 を保存しないので、q3 は使わない。
    .option arch, +xespv
    .text
    .balign 4
    .global p4_dots_s8
    .type   p4_dots_s8, @function
p4_dots_s8:
1:
    esp.zero.xacc
    esp.vld.128.ip      q0, a0, 16
    esp.vld.128.ip      q1, a1, 16
    esp.vmulas.s8.xacc  q0, q1
    esp.vld.128.ip      q0, a0, 16
    esp.vld.128.ip      q1, a1, 16
    esp.vmulas.s8.xacc  q0, q1
    esp.movx.r.xacc.l   a4
    sw                  a4, 0(a2)
    addi                a2, a2, 4
    addi                a3, a3, -1
    bnez                a3, 1b
    ret
    .size p4_dots_s8, .-p4_dots_s8

// void p4_dots_s16(const int16_t* x, const int16_t* w, int32_t* out, int count, int vecs);
// out[k] = x[0..8*vecs] と w[k*8*vecs..] の符号付き 16 ビットの内積（count >= 1, vecs >= 1）。
// 和は 32 ビットに収まること（XACC は 40 ビット。下位 32 ビットを読む）。x, w は 16 バイト境界にあること。
    .option arch, +xesploop
    .option norvc
    .balign 4
    .global p4_dots_s16
    .type   p4_dots_s16, @function
p4_dots_s16:
    addi                t5, a4, -1
2:
    mv                  a5, a0
    esp.zero.xacc
    esp.vld.128.ip      q0, a5, 16
    esp.vld.128.ip      q1, a1, 16
    beqz                t5, 4f
    mv                  t6, t5
    esp.lp.setup        0, t6, 3f
    esp.vmulas.s16.xacc.ld.ip q0, a5, 16, q0, q1
3:  esp.vld.128.ip      q1, a1, 16
4:
    esp.vmulas.s16.xacc q0, q1
    esp.movx.r.xacc.l   t4
    sw                  t4, 0(a2)
    addi                a2, a2, 4
    addi                a3, a3, -1
    bnez                a3, 2b
    ret
    .size p4_dots_s16, .-p4_dots_s16
