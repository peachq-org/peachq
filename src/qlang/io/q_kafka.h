// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_kafka — the `.kafka.c.*` natives (consumer and producer clients over a dlopen'd librdkafka), bound by
 * `.pq.load_natives`kafka`; the q surface is .kafka. */
#ifndef QLANG_IO_Q_KAFKA_H
#define QLANG_IO_Q_KAFKA_H

void q_kafka_register(void);

#endif /* QLANG_IO_Q_KAFKA_H */
