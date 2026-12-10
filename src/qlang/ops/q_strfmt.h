// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_strfmt — bind the `.str.c.printf` / `.str.c.format` natives.  Called by
 * `.pq.load_natives`; `.str` wraps the public `.str.printf` / `.str.format`. */
#ifndef QLANG_OPS_Q_STRFMT_H
#define QLANG_OPS_Q_STRFMT_H

void q_strfmt_register(void);

#endif
