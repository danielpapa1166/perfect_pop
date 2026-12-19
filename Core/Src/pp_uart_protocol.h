#ifndef PP_UART_PROTOCOL_H
#define PP_UART_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Version 1 buffered upload/live streaming. See tools/serial_receiver/PROTOCOL.md.
 * Every integer and PCM sample is little endian; structures are never sent. */
#define PP_UART_UPLOAD_MAGIC "PPAU"
#define PP_UART_UPLOAD_VERSION 1U
#define PP_UART_UPLOAD_HEADER_SIZE 16U
#define PP_UART_UPLOAD_AUDIO_BYTES 1024U
#define PP_UART_UPLOAD_MAX_PAYLOAD (4U + PP_UART_UPLOAD_AUDIO_BYTES)
#define PP_UART_UPLOAD_FRAME_SIZE \
    (PP_UART_UPLOAD_HEADER_SIZE + PP_UART_UPLOAD_MAX_PAYLOAD + 4U)
#define PP_UART_UPLOAD_CONFIG_SIZE 28U
#define PP_UART_UPLOAD_PCM_S16LE 1U
#define PP_UART_UPLOAD_CAPTURE_COMPLETE 1U
#define PP_UART_UPLOAD_CAPTURE_STOPPED 2U
#define PP_UART_UPLOAD_CAPTURE_LIVE 3U
#define PP_UART_START_FLAG_LIVE 1U

typedef enum {
    PP_UART_UPLOAD_START = 1,
    PP_UART_UPLOAD_CONFIG = 2,
    PP_UART_UPLOAD_DATA = 3,
    PP_UART_UPLOAD_END = 4,
    PP_UART_UPLOAD_ABORT = 5,
    PP_UART_HOST_READY = 6
} pp_uart_upload_message_t;

static inline void pp_uart_put_u16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static inline void pp_uart_put_u32(uint8_t *p, uint32_t value)
{
    for (size_t i = 0U; i < 4U; i++) p[i] = (uint8_t)(value >> (8U * i));
}

static inline uint32_t pp_uart_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* CRC-32/ISO-HDLC, matching Python zlib.crc32(). Keep the running state
 * unfinalized between chunks: initialize to UINT32_MAX and XOR at the end. */
static inline uint32_t pp_uart_crc32_update(uint32_t crc, const uint8_t *data, size_t size)
{
    for (size_t i = 0U; i < size; i++) {
        crc ^= data[i];
        for (unsigned bit = 0U; bit < 8U; bit++) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return crc;
}

/* Payload must already be present at buffer + HEADER_SIZE. */
static inline size_t pp_uart_upload_frame(uint8_t *buffer, uint8_t type,
                                          uint32_t transfer_id, uint32_t sequence,
                                          uint16_t payload_size)
{
    if (payload_size > PP_UART_UPLOAD_MAX_PAYLOAD) return 0U;
    memcpy(buffer, PP_UART_UPLOAD_MAGIC, 4U);
    buffer[4] = PP_UART_UPLOAD_VERSION;
    buffer[5] = type;
    pp_uart_put_u16(buffer + 6U, payload_size);
    pp_uart_put_u32(buffer + 8U, transfer_id);
    pp_uart_put_u32(buffer + 12U, sequence);
    const size_t size = PP_UART_UPLOAD_HEADER_SIZE + payload_size;
    const uint32_t crc = pp_uart_crc32_update(UINT32_MAX, buffer + 4U, size - 4U);
    pp_uart_put_u32(buffer + size, crc ^ UINT32_MAX);
    return size + 4U;
}

#endif
