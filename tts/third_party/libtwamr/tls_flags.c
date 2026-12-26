/*
 * Unfortunately the code we got from ETSI makes heavy use of two global
 * Boolean flags named Carry and Overflow that function like equally named
 * processor state flags on many CPU architectures.  They are not part
 * of persistent codec session state for either the encoder or the decoder,
 * instead they are "short-term" globals much like UNIX errno.
 *
 * Given this unfortunate reality plus the natural desire to make our
 * AMR library thread-safe (a transcoding MGW handling a large volume of
 * simultaneous calls is exactly the kind of application that would benefit
 * from utilitizing all CPU cores), our current workaround is to use
 * thread-local storage.
 */

#include "typedef.h"
#include "namespace.h"

/* 【EG800Z 移植改动 2026-10-30】去掉 __thread:
   arm-none-eabi 裸机无原生 TLS, GCC 将 __thread 访问降级为 __emutls_get_address
   函数调用, 且地址物化被提升到每个引用它的函数序言 (mult/L_mult/L_add/saturate
   等每帧被调用几十万次, 即使不触发溢出也要付 TLS 查找开销) —— 实测编码 RTF
   卡在 ~1.01 的主因。本设备编码器单实例、仅在录音任务上下文运行 (cx_amr_enc.c),
   解码器未编译, 线程安全无需求, 普通全局变量安全且快。 */
Flag Carry, Overflow;
