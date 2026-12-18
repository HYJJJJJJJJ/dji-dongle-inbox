/* backend_qmi.h — extra entry points of backend_qmi.c for tool_qmicli.c
 * (not used by the HTTP server). */
#ifndef DJAGENT_BACKEND_QMI_H
#define DJAGENT_BACKEND_QMI_H

#include "sbuf.h"

void bq_set_verbose(int v);      /* also log raw NAS/WMS query responses */
int  bq_routes(sbuf *out);       /* WMS Get Routes (read-only), human-readable; returns ql_req rc */
int  bq_scan(void);              /* run the ME/SIM scan now; returns messages stored */

#endif
