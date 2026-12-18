/* qmi_link.h — QCCI client layer for djagent on the QDC507 (MDM9607).
 *
 * Loads the module's own libqmi_encdec.so.1 -> libqmi_cci.so.1 ->
 * libqmiservices.so.1 with dlopen(RTLD_NOW|RTLD_GLOBAL), opens one raw client
 * each for WMS, Voice and NAS, and offers a synchronous raw request with a
 * timeout. Buffers are TLV-only (QCCI adds/strips the 7-byte header).
 *
 * Threading: QCCI calls the indication / error callbacks on its own reader
 * threads. They only copy (svc, msg_id, TLV bytes) into a locked queue and
 * write one byte to a pipe; everything else happens on the main thread
 * (ql_next / ql_tick). Never call ql_req from a callback. */
#ifndef DJAGENT_QMI_LINK_H
#define DJAGENT_QMI_LINK_H

#include <stddef.h>
#include <stdint.h>

enum { QL_WMS = 0, QL_VOICE = 1, QL_NAS = 2, QL_NSVC = 3 };

/* ql_req return values besides 0 (success) and >0 (QMI protocol error
 * from response TLV 0x02, e.g. 26 = NoEffect): */
#define QL_E_DOWN      (-100)   /* service not connected */
#define QL_E_NORESULT  (-101)   /* response had no TLV 0x02 */
/* -1..-21 are QCCI transport errors (QMI_TIMEOUT_ERR = -3, ...). */

/* Message ids / TLVs used by djagent (libqmi JSON + Qualcomm IDL, see
 * ../../QMI_SPEC.md; NAS ids from libqmi qmi-service-nas.json). */
#define QMI_TLV_RESULT                 0x02
#define QMI_ERR_NO_EFFECT              26
#define QMI_ERR_MISSING_ARG            17

#define QMI_WMS_SET_EVENT_REPORT       0x0001
#define QMI_WMS_EVENT_REPORT_IND       0x0001
#define QMI_WMS_RAW_SEND               0x0020
#define QMI_WMS_RAW_READ               0x0022
#define QMI_WMS_DELETE                 0x0024
#define QMI_WMS_LIST_MESSAGES          0x0031
#define QMI_WMS_GET_ROUTES             0x0033
#define QMI_WMS_GET_STORE_MAX_SIZE     0x0036
#define QMI_WMS_STORAGE_UIM            0x00
#define QMI_WMS_STORAGE_NV             0x01
#define QMI_WMS_MODE_CDMA              0x00
#define QMI_WMS_MODE_GW                0x01
#define QMI_WMS_FORMAT_CDMA            0x00
#define QMI_WMS_FORMAT_GW_PP           0x06

#define QMI_VOICE_INDICATION_REGISTER  0x0003
#define QMI_VOICE_ALL_CALL_STATUS_IND  0x002E
#define QMI_VOICE_GET_ALL_CALL_INFO    0x002F

#define QMI_NAS_GET_SERVING_SYSTEM     0x0024
#define QMI_NAS_GET_RF_BAND_INFO       0x0031
#define QMI_NAS_GET_SIGNAL_INFO        0x004F

/* Load libraries, create the pipe and try to connect every service
 * (connect_timeout_ms each). Returns -1 only when the libraries or the
 * service objects are unusable; services that failed to connect are retried
 * by ql_tick(). */
int  ql_init(unsigned connect_timeout_ms);
int  ql_fd(void);                       /* readable when work is queued */
void ql_poke(void);                     /* wake the main loop */
int  ql_up(int svc);
const char *ql_name(int svc);

int  ql_req(int svc, unsigned msg_id, const void *req, unsigned req_len,
            void *resp, unsigned resp_cap, unsigned *resp_len, unsigned timeout_ms);

typedef struct ql_ind {
    struct ql_ind *next;
    int      svc;
    unsigned msg_id;   /* 0xFFFF: service error callback (disconnect) */
    unsigned len;
    uint8_t  data[];
} ql_ind;
#define QL_MSG_SERVICE_ERROR 0xFFFFu

/* Pop the next queued indication (caller frees) or NULL. Drains the pipe. */
ql_ind *ql_next(void);
/* Main-thread housekeeping, call about once a second: releases clients whose
 * error callback fired and retries the connection every 10 s. Returns a bitmask
 * (1 << svc) of services that (re)connected since the last call. */
unsigned ql_tick(void);
unsigned long ql_dropped(void);         /* indications dropped (queue full) */
void ql_shutdown(void);

/* TLV helpers on TLV-only buffers */
const uint8_t *tlv_find(const uint8_t *b, unsigned len, uint8_t type, uint16_t *vlen);
unsigned tlv_put(uint8_t *d, uint8_t type, const void *v, uint16_t len);
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
/* "t=02 l=4 0000...; t=01 ..." summary of a TLV buffer into out */
void tlv_dump(const uint8_t *b, unsigned len, char *out, size_t cap);

#endif
