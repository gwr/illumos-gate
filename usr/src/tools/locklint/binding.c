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
 * Maintain function-owned canonical formal-to-actual binding environments.
 * Environments use compact immutable arrays because functions normally have
 * few object-bearing arguments and complete environments are context keys.
 */

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "avl.h"
#include "binding.h"
#include "statistics.h"

static int
compare_binding(const struct formal_binding *left,
    const struct formal_binding *right)
{
	int result;

	if (left->argument < right->argument)
		return (-1);
	if (left->argument > right->argument)
		return (1);
	result = AVL_PCMP(left->actual_identity, right->actual_identity);
	return (result);
}

static int
compare_binding_qsort(const void *left, const void *right)
{
	return (compare_binding(left, right));
}

static int
compare_derived_binding(const struct derived_binding *left,
    const struct derived_binding *right)
{
	int result;

	result = AVL_PCMP(left->source.analysis_object,
	    right->source.analysis_object);
	if (result != 0)
		return (result);
	result = AVL_CMP(left->source.target_offset,
	    right->source.target_offset);
	if (result != 0)
		return (result);
	return (AVL_PCMP(left->actual_identity, right->actual_identity));
}

static int
compare_derived_binding_qsort(const void *left, const void *right)
{
	return (compare_derived_binding(left, right));
}

static int
compare_target_binding(const struct formal_target_binding *left,
    const struct formal_target_binding *right)
{
	if (left->argument < right->argument)
		return (-1);
	if (left->argument > right->argument)
		return (1);
	return (AVL_PCMP(left->actual_targets, right->actual_targets));
}

static int
compare_target_binding_qsort(const void *left, const void *right)
{
	return (compare_target_binding(left, right));
}

static int
compare_constant_key(const struct formal_constant_binding *left,
    const struct formal_constant_binding *right)
{
	if (left->argument < right->argument)
		return (-1);
	if (left->argument > right->argument)
		return (1);
	if (left->is_member != right->is_member)
		return (left->is_member ? 1 : -1);
	return (AVL_CMP(left->target_offset, right->target_offset));
}

static int
compare_constant_binding(const struct formal_constant_binding *left,
    const struct formal_constant_binding *right)
{
	int result = compare_constant_key(left, right);

	if (result != 0)
		return (result);
	return (AVL_CMP(left->value, right->value));
}

static int
compare_constant_binding_qsort(const void *left, const void *right)
{
	return (compare_constant_binding(left, right));
}

static int
compare_environment(const void *left_arg, const void *right_arg)
{
	const struct binding_environment *left = left_arg;
	const struct binding_environment *right = right_arg;
	size_t count = left->count < right->count ? left->count : right->count;
	size_t index;
	int result;

	for (index = 0; index < count; index++) {
		result = compare_binding(&left->entries[index],
		    &right->entries[index]);
		if (result != 0)
			return (result);
	}
	if (left->count < right->count)
		return (-1);
	if (left->count > right->count)
		return (1);
	count = left->derived_count < right->derived_count ?
	    left->derived_count : right->derived_count;
	for (index = 0; index < count; index++) {
		result = compare_derived_binding(&left->derived_entries[index],
		    &right->derived_entries[index]);
		if (result != 0)
			return (result);
	}
	if (left->derived_count < right->derived_count)
		return (-1);
	if (left->derived_count > right->derived_count)
		return (1);
	count = left->target_count < right->target_count ?
	    left->target_count : right->target_count;
	for (index = 0; index < count; index++) {
		result = compare_target_binding(&left->target_entries[index],
		    &right->target_entries[index]);
		if (result != 0)
			return (result);
	}
	if (left->target_count < right->target_count)
		return (-1);
	if (left->target_count > right->target_count)
		return (1);
	count = left->constant_count < right->constant_count ?
	    left->constant_count : right->constant_count;
	for (index = 0; index < count; index++) {
		result = compare_constant_binding(&left->constant_entries[index],
		    &right->constant_entries[index]);
		if (result != 0)
			return (result);
	}
	if (left->constant_count < right->constant_count)
		return (-1);
	if (left->constant_count > right->constant_count)
		return (1);
	return (0);
}

void
binding_collection_create(struct binding_environment_collection *collection)
{
	avl_create(&collection->environments, compare_environment,
	    sizeof (struct binding_environment),
	    offsetof(struct binding_environment, by_value));
}

void
binding_collection_free(struct binding_environment_collection *collection)
{
	struct binding_environment *environment;
	void *cookie = NULL;

	statistics.cleanup_binding_environments_enum++;
	while ((environment = avl_destroy_nodes(&collection->environments,
	    &cookie)) != NULL)
		free(environment);
	avl_destroy(&collection->environments);
}

/*
 * Copy, sort, validate, and intern one complete environment.  Allocation or
 * validation failure leaves both output arguments unchanged.
 */
int
binding_environment_intern_complete(
    struct binding_environment_collection *collection,
    const struct formal_binding *entries, size_t count,
    const struct derived_binding *derived_entries, size_t derived_count,
    const struct formal_target_binding *target_entries, size_t target_count,
    const struct formal_constant_binding *constant_entries,
    size_t constant_count,
    struct binding_environment **result, bool *existed)
{
	struct binding_environment *candidate;
	struct binding_environment *environment;
	avl_index_t where;
	size_t derived_size;
	size_t formal_size;
	size_t target_size;
	size_t constant_size;
	size_t index;
	size_t size;

	if ((count != 0 && entries == NULL) ||
	    (derived_count != 0 && derived_entries == NULL) ||
	    (target_count != 0 && target_entries == NULL) ||
	    (constant_count != 0 && constant_entries == NULL))
		return (EINVAL);
	if (count > SIZE_MAX / sizeof (*entries) ||
	    derived_count > SIZE_MAX / sizeof (*derived_entries) ||
	    target_count > SIZE_MAX / sizeof (*target_entries) ||
	    constant_count > SIZE_MAX / sizeof (*constant_entries))
		return (EOVERFLOW);
	formal_size = count * sizeof (*entries);
	derived_size = derived_count * sizeof (*derived_entries);
	target_size = target_count * sizeof (*target_entries);
	constant_size = constant_count * sizeof (*constant_entries);
	if (formal_size > SIZE_MAX - sizeof (*candidate) ||
	    derived_size > SIZE_MAX - sizeof (*candidate) - formal_size ||
	    target_size > SIZE_MAX - sizeof (*candidate) - formal_size -
	    derived_size ||
	    constant_size > SIZE_MAX - sizeof (*candidate) - formal_size -
	    derived_size - target_size)
		return (EOVERFLOW);
	size = sizeof (*candidate) + formal_size + derived_size + target_size +
	    constant_size;
	candidate = calloc(1, size);
	if (candidate == NULL)
		return (ENOMEM);
	candidate->count = count;
	candidate->derived_count = derived_count;
	candidate->target_count = target_count;
	candidate->constant_count = constant_count;
	candidate->derived_entries =
	    (struct derived_binding *)((char *)candidate->entries +
	    formal_size);
	candidate->target_entries =
	    (struct formal_target_binding *)((char *)candidate->
	    derived_entries + derived_size);
	candidate->constant_entries =
	    (struct formal_constant_binding *)((char *)candidate->
	    target_entries + target_size);
	if (count != 0) {
		(void) memcpy(candidate->entries, entries,
		    formal_size);
		qsort(candidate->entries, count, sizeof (*entries),
		    compare_binding_qsort);
	}
	if (derived_count != 0) {
		(void) memcpy(candidate->derived_entries, derived_entries,
		    derived_size);
		qsort(candidate->derived_entries, derived_count,
		    sizeof (*derived_entries), compare_derived_binding_qsort);
	}
	if (target_count != 0) {
		(void) memcpy(candidate->target_entries, target_entries,
		    target_size);
		qsort(candidate->target_entries, target_count,
		    sizeof (*target_entries), compare_target_binding_qsort);
	}
	if (constant_count != 0) {
		(void) memcpy(candidate->constant_entries, constant_entries,
		    constant_size);
		qsort(candidate->constant_entries, constant_count,
		    sizeof (*constant_entries), compare_constant_binding_qsort);
	}
	for (index = 0; index < count; index++) {
		if (candidate->entries[index].actual_identity == NULL ||
		    (index != 0 &&
		    candidate->entries[index - 1].argument ==
		    candidate->entries[index].argument)) {
			free(candidate);
			return (EINVAL);
		}
	}
	for (index = 0; index < derived_count; index++) {
		struct derived_binding *binding =
		    &candidate->derived_entries[index];

		if (binding->source.analysis_object == NULL ||
		    binding->actual_identity == NULL || (index != 0 &&
		    candidate->derived_entries[index - 1].
		    source.analysis_object == binding->source.analysis_object &&
		    candidate->derived_entries[index - 1].
		    source.target_offset == binding->source.target_offset)) {
			free(candidate);
			return (EINVAL);
		}
	}
	for (index = 0; index < target_count; index++) {
		struct formal_target_binding *binding =
		    &candidate->target_entries[index];

		if (binding->actual_targets == NULL || (index != 0 &&
		    candidate->target_entries[index - 1].argument ==
		    binding->argument)) {
			free(candidate);
			return (EINVAL);
		}
	}
	for (index = 0; index < constant_count; index++) {
		if (index != 0 && compare_constant_key(
		    &candidate->constant_entries[index - 1],
		    &candidate->constant_entries[index]) == 0) {
			free(candidate);
			return (EINVAL);
		}
	}
	environment = avl_find(&collection->environments, candidate, &where);
	if (environment != NULL) {
		free(candidate);
		*result = environment;
		*existed = true;
		return (0);
	}
	avl_insert(&collection->environments, candidate, where);
	*result = candidate;
	*existed = false;
	return (0);
}

int
binding_environment_intern_targets(
    struct binding_environment_collection *collection,
    const struct formal_binding *entries, size_t count,
    const struct derived_binding *derived_entries, size_t derived_count,
    const struct formal_target_binding *target_entries, size_t target_count,
    struct binding_environment **result, bool *existed)
{
	return (binding_environment_intern_complete(collection, entries, count,
	    derived_entries, derived_count, target_entries, target_count, NULL,
	    0, result, existed));
}

int
binding_environment_intern(struct binding_environment_collection *collection,
    const struct formal_binding *entries, size_t count,
    const struct derived_binding *derived_entries, size_t derived_count,
    struct binding_environment **result, bool *existed)
{
	return (binding_environment_intern_targets(collection, entries, count,
	    derived_entries, derived_count, NULL, 0, result, existed));
}

const struct lock_identity *
binding_environment_lookup(const struct binding_environment *environment,
    unsigned int argument)
{
	size_t low = 0;
	size_t high;

	if (environment == NULL)
		return (NULL);
	high = environment->count;
	while (low < high) {
		size_t middle = low + (high - low) / 2;
		const struct formal_binding *binding =
		    &environment->entries[middle];

		if (argument < binding->argument) {
			high = middle;
		} else if (argument > binding->argument) {
			low = middle + 1;
		} else {
			return (binding->actual_identity);
		}
	}
	return (NULL);
}

const struct lock_identity *
binding_environment_lookup_derived(
    const struct binding_environment *environment,
    struct lock_identity_key source)
{
	size_t low = 0;
	size_t high;

	if (environment == NULL)
		return (NULL);
	high = environment->derived_count;
	while (low < high) {
		size_t middle = low + (high - low) / 2;
		const struct derived_binding *binding =
		    &environment->derived_entries[middle];
		int result;

		result = AVL_PCMP(source.analysis_object,
		    binding->source.analysis_object);
		if (result == 0) {
			result = AVL_CMP(source.target_offset,
			    binding->source.target_offset);
		}
		if (result < 0)
			high = middle;
		else if (result > 0)
			low = middle + 1;
		else
			return (binding->actual_identity);
	}
	return (NULL);
}

const struct call_target_set *
binding_environment_lookup_targets(
    const struct binding_environment *environment, unsigned int argument)
{
	size_t low = 0;
	size_t high;

	if (environment == NULL)
		return (NULL);
	high = environment->target_count;
	while (low < high) {
		size_t middle = low + (high - low) / 2;
		const struct formal_target_binding *binding =
		    &environment->target_entries[middle];

		if (argument < binding->argument) {
			high = middle;
		} else if (argument > binding->argument) {
			low = middle + 1;
		} else {
			return (binding->actual_targets);
		}
	}
	return (NULL);
}

static bool
lookup_constant(const struct binding_environment *environment,
    const struct formal_constant_binding *key, long long *value)
{
	size_t low = 0;
	size_t high;

	if (environment == NULL)
		return (false);
	high = environment->constant_count;
	while (low < high) {
		size_t middle = low + (high - low) / 2;
		const struct formal_constant_binding *binding =
		    &environment->constant_entries[middle];
		int result = compare_constant_key(key, binding);

		if (result < 0) {
			high = middle;
		} else if (result > 0) {
			low = middle + 1;
		} else {
			*value = binding->value;
			return (true);
		}
	}
	return (false);
}

bool
binding_environment_lookup_constant(
    const struct binding_environment *environment, unsigned int argument,
    long long *value)
{
	struct formal_constant_binding key = { .argument = argument };

	return (lookup_constant(environment, &key, value));
}

bool
binding_environment_lookup_member(
    const struct binding_environment *environment, unsigned int argument,
    int64_t offset, long long *value)
{
	struct formal_constant_binding key = {
		.argument = argument,
		.is_member = true,
		.target_offset = offset
	};

	return (lookup_constant(environment, &key, value));
}

size_t
binding_environment_count(
    struct binding_environment_collection *collection)
{
	return (avl_numnodes(&collection->environments));
}

size_t
binding_environment_entry_count(
    struct binding_environment_collection *collection)
{
	struct binding_environment *environment;
	size_t count = 0;

	for (environment = avl_first(&collection->environments);
	    environment != NULL;
	    environment = AVL_NEXT(&collection->environments, environment))
		count += environment->count + environment->derived_count +
		    environment->target_count + environment->constant_count;
	return (count);
}
