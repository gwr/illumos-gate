/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright 2026 Gordon W. Ross
 */

#ifndef TRACK_VALUE_H
#define	TRACK_VALUE_H

/*
 * Record invariant member values selected by TRACK_VALUE and look them
 * up by object and byte offset for call bindings and branch conditions.
 * A successful object lookup can return an explicit null pointer.
 * A failed lookup leaves the output unchanged.
 */

#include <stdbool.h>
#include <stdint.h>

struct object_identity;
struct symbol;
struct translation_unit;
struct type_member;

void track_value_record(struct translation_unit *, struct symbol *);
bool track_value_lookup_integer(const struct object_identity *, int64_t,
    const struct type_member *, long long *);
bool track_value_lookup_object(const struct object_identity *, int64_t,
    const struct type_member *, const struct object_identity **);
void track_value_fini(void);

#endif /* TRACK_VALUE_H */
