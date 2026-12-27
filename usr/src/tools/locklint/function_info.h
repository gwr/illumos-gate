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

#ifndef FUNCTION_INFO_H
#define	FUNCTION_INFO_H

#include <stdbool.h>
#include <stddef.h>

#include "avl.h"
#include "binding.h"
#include "context.h"
#include "lock_identity.h"

struct entrypoint;
struct ll_type;
struct translation_unit;

/*
 * One function-wide ASSUMING_PROTECTED entry contract.  The selected region
 * and optional mutex use formal-relative or canonical absolute coordinates,
 * so resolved calls can map them without retaining a flow-state dependency.
 */
struct assumed_region {
	struct visibility_region region;
	enum lock_analysis_object_type object_type;
	struct lock_identity_key mutex;
	enum lock_analysis_object_type mutex_object_type;
	const struct instruction *marker;
	char *name;
	char *mutex_name;
	bool valid;
	bool has_mutex;
	struct assumed_region *next;
};

/*
 * One exact function-pointer load rooted in a pointer formal.  These demands
 * are collected once per function so calls can later project only stored
 * targets which the callee actually observes.
 */
struct stored_target_demand {
	int64_t target_offset;
	uint64_t target_length;
	unsigned int argument;
};

/*
 * A load or store of a selected integer or object pointer member.
 * Only integer loads use argument to request a formal member binding.
 */
struct tracked_access {
	const struct instruction *instruction;
	const struct type_member *member;
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	unsigned int argument;
};

/*
 * A function may need an incoming member value solely to pass it on.
 * Conflicting members at one formal and offset leave the slot ambiguous
 * (member NULL).
 */
struct member_demand {
	const struct type_member *member;
	int64_t target_offset;
	unsigned int argument;
};

/*
 * Zero-based integer or enum formal arguments whose exact constant values
 * distinguish function contexts.  Entries are sorted by argument number.
 */
struct discriminant_formals {
	unsigned int *arguments;
	size_t count;
	size_t capacity;
};

/*
 * One command-declared lock assertion applied at effective function entry.
 * Formal-relative keys are rebound through ordinary call bindings; canonical
 * object keys remain absolute.  The short name omits a formal root so
 * diagnostics match source ASSERT() naming.
 */
struct entry_lock_requirement {
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	unsigned int asserted_modes;
	char *name;
	char *command_file;
	unsigned long command_line;
	struct entry_lock_requirement *next;
};

/*
 * One exact callback assignment in a coherently initialized operation family.
 * Offsets are relative to the object returned by the setup function.
 */
struct operation_family_entry {
	avl_node_t by_region;
	int64_t target_offset;
	uint64_t target_length;
	const struct call_target_set *targets;
	const struct instruction *assignment;
};

/*
 * One setup function's coherent operation-family assignment set.
 * Profiles and their entries are immutable once inserted into their owning
 * collections, so both AVL keys remain stable.
 */
struct operation_family_profile {
	avl_node_t by_content;
	const struct ll_type *type;
	avl_tree_t entries;
	size_t count;
};

/*
 * Shared semantic state for one function.  Callgraph indexing and collection
 * linkage are intentionally private to callgraph.c.
 */
struct function_info {
	/* Functions and their retained Sparse objects belong to one parse. */
	struct translation_unit *tu;
	struct entrypoint *ep;
	struct binding_environment_collection bindings;
	struct function_context_collection contexts;
	struct assumed_region *assumed_regions;
	struct assumed_region **assumed_regions_tail;
	struct entry_lock_requirement *entry_lock_requirements;
	struct entry_lock_requirement **entry_lock_requirements_tail;
	struct lock_identity_key *derived_protectors;
	size_t derived_protector_count;
	size_t derived_protector_capacity;
	struct stored_target_demand *stored_target_demands;
	size_t stored_target_demand_count;
	size_t stored_target_demand_capacity;
	struct tracked_access *tracked_accesses;
	size_t tracked_access_count;
	struct member_demand *member_demands;
	size_t member_demand_count;
	struct discriminant_formals discriminants;
	avl_tree_t operation_family_profiles;
	size_t operation_family_profile_count;
	unsigned int root_reasons;
	bool reachable_from_root;
	bool entry_no_competing_threads;
	bool async_entry;
};

#endif /* FUNCTION_INFO_H */
