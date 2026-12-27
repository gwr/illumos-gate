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

/*
 * Keep explicit initializers for members selected by TRACK_VALUE.
 * These facts are shared across translation units.  Stores seen during
 * analysis affect call bindings only, never this dictionary.
 */

#include <stddef.h>
#include <stdlib.h>

#include "annotations.h"
#include "avl.h"
#include "expression.h"
#include "identity.h"
#include "lib.h"
#include "symbol.h"
#include "track_value.h"
#include "type.h"

struct tracked_value {
	const struct object_identity *object;
	int64_t offset;
	const struct type_member *member;
	long long value;
	avl_node_t by_slot;
};

static avl_tree_t values;
static bool values_ready;

static int
track_value_compare(const void *a, const void *b)
{
	const struct tracked_value *left = a;
	const struct tracked_value *right = b;
	int result = AVL_PCMP(left->object, right->object);

	if (result != 0)
		return (result);
	return (AVL_CMP(left->offset, right->offset));
}

/*
 * A conflicting initializer leaves the slot ambiguous for every lookup.
 */
static void
track_value_insert(const struct object_identity *object, int64_t offset,
    const struct type_member *member, long long value)
{
	struct tracked_value key = { .object = object, .offset = offset };
	struct tracked_value *entry;
	avl_index_t where;

	if (!values_ready) {
		avl_create(&values, track_value_compare, sizeof (*entry),
		    offsetof(struct tracked_value, by_slot));
		values_ready = true;
	}
	entry = avl_find(&values, &key, &where);
	if (entry != NULL) {
		if (entry->member != member || entry->value != value)
			entry->member = NULL;
		return;
	}
	entry = malloc(sizeof (*entry));
	if (entry == NULL)
		die("cannot allocate tracked value");
	*entry = key;
	entry->member = member;
	entry->value = value;
	avl_insert(&values, entry, where);
}

/*
 * Sparse has folded constants and positioned explicit initializers.
 * An omitted member may be assigned later, so do not infer a zero.
 */
void
track_value_record(struct translation_unit *tu, struct symbol *sym)
{
	struct expression *init = sym->initializer;
	struct expression *entry;
	const struct object_identity *object = NULL;

	if ((sym->ctype.modifiers & MOD_TOPLEVEL) == 0 ||
	    init == NULL || init->type != EXPR_INITIALIZER)
		return;
	FOR_EACH_PTR(init->expr_list, entry) {
		const struct type_member *member;

		if (entry->type != EXPR_POS || entry->init_nr != 1 ||
		    entry->init_expr->type != EXPR_VALUE)
			continue;
		member = type_member_lookup_exact(entry->ctype);
		if (!locklint_tracks_member(member))
			continue;
		if (object == NULL) {
			object = locklint_object_identity(tu, sym);
			if (object == NULL)
				return;
		}
		track_value_insert(object, entry->init_offset, member,
		    entry->init_expr->value);
	} END_FOR_EACH_PTR(entry);
}

bool
track_value_lookup_integer(const struct object_identity *object, int64_t offset,
    const struct type_member *member, long long *value)
{
	struct tracked_value key = { .object = object, .offset = offset };
	const struct tracked_value *entry;

	if (!values_ready || member == NULL)
		return (false);
	entry = avl_find(&values, &key, NULL);
	if (entry == NULL || entry->member != member)
		return (false);
	*value = entry->value;
	return (true);
}

void
track_value_fini(void)
{
	struct tracked_value *entry;
	void *cookie = NULL;

	if (!values_ready)
		return;
	while ((entry = avl_destroy_nodes(&values, &cookie)) != NULL)
		free(entry);
	avl_destroy(&values);
	values_ready = false;
}
