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
 * Exercise canonical formal-to-actual binding environments independently of
 * Sparse parsing, function contexts, and checker behavior.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "binding.h"

static unsigned int failures;

static void
check(bool condition, const char *message)
{
	if (condition)
		return;
	(void) fprintf(stderr, "FAIL: %s\n", message);
	failures++;
}

static void
test_interning(void)
{
	struct binding_environment_collection collection;
	unsigned int identities[2];
	const struct lock_identity *first =
	    (const struct lock_identity *)&identities[0];
	const struct lock_identity *second =
	    (const struct lock_identity *)&identities[1];
	struct formal_binding ordered[] = {
		{ .argument = 0, .actual_identity = first },
		{ .argument = 2, .actual_identity = second }
	};
	struct formal_binding reversed[] = {
		{ .argument = 2, .actual_identity = second },
		{ .argument = 0, .actual_identity = first }
	};
	struct formal_binding aliases[] = {
		{ .argument = 0, .actual_identity = first },
		{ .argument = 2, .actual_identity = first }
	};
	struct formal_constant_binding constants[] = {
		{ .argument = 3, .value = 2 },
		{ .argument = 1, .value = 1 }
	};
	struct formal_constant_binding reversed_constants[] = {
		{ .argument = 1, .value = 1 },
		{ .argument = 3, .value = 2 }
	};
	struct formal_constant_binding changed_constants[] = {
		{ .argument = 1, .value = 2 },
		{ .argument = 3, .value = 2 }
	};
	struct derived_binding derived[] = {
		{
			.source = {
				.analysis_object = &identities[1],
				.target_offset = 16
			},
			.actual_identity = second
		}
	};
	struct binding_environment *environment;
	struct binding_environment *same;
	struct binding_environment *alias_environment;
	struct binding_environment *constant_environment;
	struct binding_environment *changed_environment;
	struct binding_environment *empty;
	long long value;
	bool existed;
	int error;

	binding_collection_create(&collection);
	error = binding_environment_intern(&collection, NULL, 0, NULL, 0,
	    &empty, &existed);
	check(error == 0 && !existed, "create empty binding environment");
	check(empty->count == 0, "empty binding environment has no entries");

	error = binding_environment_intern(&collection, ordered, 2, derived, 1,
	    &environment, &existed);
	check(error == 0 && !existed, "create binding environment");
	check(environment->count == 2, "binding environment has two entries");
	check(environment->entries[0].argument == 0 &&
	    environment->entries[1].argument == 2,
	    "binding environment is sorted by formal argument");
	check(binding_environment_lookup(environment, 0) == first,
	    "find first formal binding");
	check(binding_environment_lookup(environment, 2) == second,
	    "find second formal binding");
	check(binding_environment_lookup(environment, 1) == NULL,
	    "missing formal binding is absent");
	check(binding_environment_lookup(NULL, 0) == NULL,
	    "missing environment has no bindings");
	check(binding_environment_lookup_derived(environment,
	    derived[0].source) == second, "find derived binding");
	check(binding_environment_lookup_derived(environment,
	    (struct lock_identity_key) {
		.analysis_object = &identities[1],
		.target_offset = 8
	    }) == NULL, "different derived offset is absent");

	error = binding_environment_intern(&collection, reversed, 2, derived, 1,
	    &same, &existed);
	check(error == 0 && existed && same == environment,
	    "binding insertion order reuses canonical environment");

	error = binding_environment_intern(&collection, aliases, 2, NULL, 0,
	    &alias_environment, &existed);
	check(error == 0 && !existed,
	    "distinct formal alias relationship creates environment");
	check(alias_environment->entries[0].actual_identity ==
	    alias_environment->entries[1].actual_identity,
	    "binding environment preserves exact aliases");

	error = binding_environment_intern_complete(&collection, NULL, 0,
	    NULL, 0, NULL, 0, constants, 2, &constant_environment, &existed);
	check(error == 0 && !existed, "create constant binding environment");
	check(binding_environment_lookup_constant(constant_environment, 1,
	    &value) && value == 1, "find first constant binding");
	check(binding_environment_lookup_constant(constant_environment, 3,
	    &value) && value == 2, "find second constant binding");
	check(!binding_environment_lookup_constant(constant_environment, 2,
	    &value), "missing constant binding is absent");
	error = binding_environment_intern_complete(&collection, NULL, 0,
	    NULL, 0, NULL, 0, reversed_constants, 2, &same, &existed);
	check(error == 0 && existed && same == constant_environment,
	    "constant insertion order reuses canonical environment");
	error = binding_environment_intern_complete(&collection, NULL, 0,
	    NULL, 0, NULL, 0, changed_constants, 2, &changed_environment,
	    &existed);
	check(error == 0 && !existed,
	    "distinct constant value creates binding environment");
	check(binding_environment_count(&collection) == 5,
	    "collection owns five canonical binding environments");
	check(binding_environment_entry_count(&collection) == 9,
	    "binding environments retain nine entries");

	binding_collection_free(&collection);
}

/*
 * A member at offset zero and a scalar formal have distinct binding keys.
 * Two members of the same argument must also remain independent.
 */
static void
test_member_constants(void)
{
	struct binding_environment_collection collection;
	struct formal_constant_binding constants[] = {
		{ .argument = 0, .is_member = true, .target_offset = 8,
		    .value = 1 },
		{ .argument = 0, .is_member = true, .value = 0 }
	};
	struct binding_environment *environment;
	long long value;
	bool existed;
	int error;

	binding_collection_create(&collection);
	error = binding_environment_intern_complete(&collection, NULL, 0,
	    NULL, 0, NULL, 0, constants, 2, &environment, &existed);
	check(error == 0 && !existed, "bind two members of one argument");
	if (error == 0) {
		check(binding_environment_lookup_member(environment, 0, 0,
		    &value) && value == 0, "find zero at offset zero");
		check(binding_environment_lookup_member(environment, 0, 8,
		    &value) && value == 1, "find second member");
		check(!binding_environment_lookup_constant(environment, 0,
		    &value), "member does not supply scalar argument");
	}
	constants[1].is_member = false;
	error = binding_environment_intern_complete(&collection, NULL, 0,
	    NULL, 0, NULL, 0, constants, 2, &environment, &existed);
	check(error == 0 && !existed, "scalar changes binding identity");
	constants[1] = constants[0];
	constants[1].value = 2;
	error = binding_environment_intern_complete(&collection, NULL, 0,
	    NULL, 0, NULL, 0, constants, 2, &environment, &existed);
	check(error == EINVAL, "reject duplicate member bindings");
	binding_collection_free(&collection);
}

static void
test_errors(void)
{
	struct binding_environment_collection collection;
	unsigned int identities[2];
	struct formal_binding duplicate[] = {
		{ .argument = 1,
		    .actual_identity =
		    (const struct lock_identity *)&identities[0] },
		{ .argument = 1,
		    .actual_identity =
		    (const struct lock_identity *)&identities[0] }
	};
	struct derived_binding duplicate_derived[] = {
		{
			.source = {
				.analysis_object = &identities[0],
				.target_offset = 8
			},
			.actual_identity =
			    (const struct lock_identity *)&identities[0]
		},
		{
			.source = {
				.analysis_object = &identities[0],
				.target_offset = 8
			},
			.actual_identity =
			    (const struct lock_identity *)&identities[1]
		}
	};
	struct derived_binding missing_derived = {
		.source.analysis_object = &identities[0]
	};
	struct formal_binding missing = { .argument = 0 };
	struct formal_constant_binding duplicate_constants[] = {
		{ .argument = 1, .value = 1 },
		{ .argument = 1, .value = 2 }
	};
	struct binding_environment *environment = NULL;
	bool existed = true;
	int error;

	binding_collection_create(&collection);
	error = binding_environment_intern(&collection, duplicate, 2, NULL, 0,
	    &environment, &existed);
	check(error == EINVAL, "duplicate formal binding is rejected");
	check(environment == NULL && existed,
	    "duplicate error preserves output arguments");
	error = binding_environment_intern(&collection, &missing, 1, NULL, 0,
	    &environment, &existed);
	check(error == EINVAL, "missing actual identity is rejected");
	error = binding_environment_intern(&collection, NULL, 0,
	    duplicate_derived, 2, &environment, &existed);
	check(error == EINVAL, "duplicate derived binding is rejected");
	error = binding_environment_intern(&collection, NULL, 0,
	    &missing_derived, 1, &environment, &existed);
	check(error == EINVAL,
	    "derived binding without actual identity is rejected");
	error = binding_environment_intern_complete(&collection, NULL, 0,
	    NULL, 0, NULL, 0, duplicate_constants, 2, &environment,
	    &existed);
	check(error == EINVAL, "duplicate constant binding is rejected");
	check(binding_environment_count(&collection) == 0,
	    "invalid bindings are not retained");

	binding_collection_free(&collection);
}

static void
test_collection_ownership(void)
{
	struct binding_environment_collection first;
	struct binding_environment_collection second;
	unsigned int identity;
	struct formal_binding binding = {
		.argument = 0,
		.actual_identity = (const struct lock_identity *)&identity
	};
	struct binding_environment *first_environment;
	struct binding_environment *second_environment;
	bool existed;
	int error;

	binding_collection_create(&first);
	binding_collection_create(&second);
	error = binding_environment_intern(&first, &binding, 1, NULL, 0,
	    &first_environment, &existed);
	check(error == 0, "create first collection environment");
	error = binding_environment_intern(&second, &binding, 1, NULL, 0,
	    &second_environment, &existed);
	check(error == 0 && !existed,
	    "second collection owns distinct environment");
	check(second_environment != first_environment,
	    "environments are interned per collection");

	binding_collection_free(&second);
	binding_collection_free(&first);
}

int
main(void)
{
	test_interning();
	test_member_constants();
	test_errors();
	test_collection_ownership();
	return (failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
}
