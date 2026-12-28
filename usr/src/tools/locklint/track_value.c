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
#include "target.h"
#include "track_value.h"
#include "type.h"

/* The selected member's declared type determines which value is present. */
union member_value {
	long long integer;
	const struct object_identity *target;
};

struct tracked_value {
	const struct object_identity *object;
	int64_t offset;
	const struct type_member *member;
	union member_value value;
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
    const struct type_member *member, union member_value value)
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
		if (entry->member != member ||
		    (is_ptr_type(member->representative->ctype.base_type) ?
		    entry->value.target != value.target :
		    entry->value.integer != value.integer))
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
 * Sparse flattens an array designator into an element type and a byte
 * offset from the start of the object.  Recover the direct struct member
 * only for a whole element of that array.
 */
static const struct type_member *
track_value_array_member(struct symbol *sym, struct expression *entry)
{
	struct symbol *type = type_node_strip(sym->ctype.base_type);
	struct symbol *field;
	int width;

	if (type->type != SYM_STRUCT || !is_ptr_type(entry->ctype))
		return (NULL);
	width = bits_to_bytes(entry->ctype->bit_size);
	if (width <= 0)
		return (NULL);
	FOR_EACH_PTR(type->symbol_list, field) {
		struct symbol *array = type_node_strip(field->ctype.base_type);
		unsigned long offset;

		if (array->type != SYM_ARRAY ||
		    array->ctype.base_type != entry->ctype ||
		    field->offset > entry->init_offset || field->bit_size <= 0)
			continue;
		offset = entry->init_offset - field->offset;
		if (offset < bits_to_bytes(field->bit_size) &&
		    offset % width == 0)
			return (type_member_lookup_exact(field));
	} END_FOR_EACH_PTR(field);
	return (NULL);
}

/*
 * Braces around an array preserve a nested list.  Sparse has already
 * made its element offsets relative to the enclosing object.
 */
static void
track_value_record_list(struct translation_unit *tu, struct symbol *sym,
    struct expression *init)
{
	struct expression *entry;
	const struct object_identity *object = NULL;

	FOR_EACH_PTR(init->expr_list, entry) {
		const struct type_member *member;
		struct expression *expr;
		union member_value value;

		if (entry->type == EXPR_INITIALIZER && entry->ctype != NULL &&
		    is_array_type(entry->ctype)) {
			track_value_record_list(tu, sym, entry);
			continue;
		}
		if (entry->type != EXPR_POS || entry->init_nr != 1)
			continue;
		member = type_member_lookup_exact(entry->ctype);
		if (member == NULL)
			member = track_value_array_member(sym, entry);
		if (!locklint_tracks_member(member))
			continue;
		expr = entry->init_expr;
		if (is_ptr_type(member->representative->ctype.base_type)) {
			/* A void * element often has an implicit cast. */
			while ((expr->type == EXPR_IMPLIED_CAST ||
			    expr->type == EXPR_CAST) &&
			    is_ptr_type(expr->cast_expression->ctype))
				expr = expr->cast_expression;
			if (expr->type == EXPR_VALUE && expr->value == 0) {
				value.target = NULL;
			} else if (expr->type == EXPR_SYMBOL) {
				value.target = locklint_object_identity(tu,
				    expr->symbol);
				if (value.target == NULL)
					continue;
			} else {
				continue;
			}
		} else {
			if (expr->type != EXPR_VALUE)
				continue;
			value.integer = expr->value;
		}
		if (object == NULL) {
			object = locklint_object_identity(tu, sym);
			if (object == NULL)
				return;
		}
		track_value_insert(object, entry->init_offset, member, value);
	} END_FOR_EACH_PTR(entry);
}

/*
 * Sparse has folded constants and positioned explicit initializers.
 * An omitted member may be assigned later, so do not infer a zero.
 */
void
track_value_record(struct translation_unit *tu, struct symbol *sym)
{
	struct expression *init = sym->initializer;

	if ((sym->ctype.modifiers & MOD_TOPLEVEL) == 0 ||
	    init == NULL || init->type != EXPR_INITIALIZER)
		return;
	track_value_record_list(tu, sym, init);
}

static const struct tracked_value *
track_value_lookup(const struct object_identity *object, int64_t offset,
    const struct type_member *member, bool pointer)
{
	struct tracked_value key = { .object = object, .offset = offset };
	const struct tracked_value *entry;

	if (!values_ready || member == NULL ||
	    is_ptr_type(member->representative->ctype.base_type) != pointer)
		return (NULL);
	entry = avl_find(&values, &key, NULL);
	return (entry != NULL && entry->member == member ? entry : NULL);
}

bool
track_value_lookup_integer(const struct object_identity *object, int64_t offset,
    const struct type_member *member, long long *value)
{
	const struct tracked_value *entry =
	    track_value_lookup(object, offset, member, false);

	if (entry == NULL)
		return (false);
	*value = entry->value.integer;
	return (true);
}

bool
track_value_lookup_object(const struct object_identity *object, int64_t offset,
    const struct type_member *member, const struct object_identity **target)
{
	const struct tracked_value *entry =
	    track_value_lookup(object, offset, member, true);

	if (entry == NULL)
		return (false);
	*target = entry->value.target;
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
