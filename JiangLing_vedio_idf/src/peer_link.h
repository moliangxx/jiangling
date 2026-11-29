/*
 * peer_link.h —— 板间 UART（S3 心跳/端点 + S4 拍照链路）
 *
 * 帧格式与 Arduino 版逐字节一致：`AA | SEQ | TYPE | LEN | PAYLOAD | CRC8`，
 * CRC8 覆盖 SEQ~PAYLOAD（不含帧头 0xAA），UART1 TX=GPIO1 / RX=GPIO2 @ 921600。
 * 副板只发 0xF2/0xF3/0xF4/0xF6/0xF7，不发 0xF1（总览 §3.6.3）。
 */
#ifndef JIANGLING_VEDIO_IDF_PEER_LINK_H
#define JIANGLING_VEDIO_IDF_PEER_LINK_H

#include <stdint.h>

/** 初始化 UART1（不建事件队列，用阻塞读） */
void peer_boot(void);

/** 独立任务：收帧、解析、执行（含拍照；拍照期间会阻塞本任务 1~2 s） */
void peer_task(void *arg);

/** 0xF3 心跳（200 ms 一次）。由 net_task 调用：拍照期间也要保持心跳，避免主板判离线 */
void peer_send_state(void);

/** 0xF4 视频端点（连上/变化时立即，之后每 5 s 幂等重发） */
void peer_send_endpoint(void);

/** 0xF6 运行时硬件容量（Flash/PSRAM 实测，每 5 s 幂等重发） */
void peer_send_hw(void);

/**
 * 0xF7 副板文本日志（2026-11-27）：实机外接电源、看不到串口时，
 * 把 [STAT]/拍照结果等诊断文本经主板转成 LOG 文本帧给 App。
 * level：0=D 1=E 2=W 3=I；UTF-8 文本，超长按字符边界截断到 95 B。
 */
void peer_send_log(uint8_t level, const char *utf8);

#endif  // JIANGLING_VEDIO_IDF_PEER_LINK_H
