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
 * Drive the caller-context fixed point over retained Sparse control-flow
 * graphs.  Lock operations update immutable local semantic states, while
 * result-sensitive operations retain their selected outcome in the analysis
 * point until its branch.  Resolved calls distinguish canonical
 * pointer-formal bindings and transfer state through callees.  Diagnostics
 * consume the complete fixed point so branch-dependent lock state is reported
 * coherently.
 */

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "access.h"
#include "analysis.h"
#include "annotations.h"
#include "assertions.h"
#include "binding.h"
#include "bits.h"
#include "callgraph.h"
#include "context.h"
#include "dependency.h"
#include "diagnostics.h"
#include "events.h"
#include "expression.h"
#include "flowgraph.h"
#include "function_info.h"
#include "identity.h"
#include "lib.h"
#include "linearize.h"
#include "lock_identity.h"
#include "lock_order.h"
#include "provenance.h"
#include "statistics.h"
#include "protection_audit.h"
#include "symbol.h"
#include "timing.h"
#include "track_value.h"
#include "type.h"
#include "worklist.h"

#define	DISTRIBUTION_POWER_BUCKETS	12
#define	DISTRIBUTION_BAR_WIDTH		40

struct analysis_counts {
	size_t roots;
	size_t functions;
	size_t semantic_states_created;
	size_t semantic_states_reused;
	size_t binding_environments_created;
	size_t binding_environments_reused;
	size_t binding_identities_composed;
	size_t contexts_created;
	size_t contexts_reused;
	size_t point_states_created;
	size_t point_states_reused;
	size_t exits_created;
	size_t exits_reused;
	size_t continuations_created;
	size_t continuations_reused;
	size_t provenance_edges_created;
	size_t provenance_edges_reused;
	size_t lock_identities_created;
	size_t lock_identities_reused;
	size_t lock_identities_unresolved;
	size_t lock_transitions_applied;
	size_t lock_transitions_deferred;
	size_t visibility_transitions_applied;
	size_t visibility_transitions_deferred;
	size_t visibility_transitions_unresolved;
	size_t wait_exemption_transitions_applied;
	size_t wait_exemption_transitions_deferred;
	size_t wait_exemption_transitions_unresolved;
	size_t competition_transitions_applied;
	size_t competition_backedges_widened;
	size_t competition_backedges_covered;
	size_t return_states_mapped;
	size_t return_locks_filtered;
	size_t reactivations;
};

/*
 * Exact small-count buckets expose the boundary used to choose between lists
 * and indexed collections.  Two fixed overflow buckets retain useful shape
 * without memory proportional to the largest observed owner.
 */
struct distribution {
	size_t samples;
	size_t total;
	size_t maximum;
	size_t buckets[DISTRIBUTION_POWER_BUCKETS + 1];
	size_t overflow;
	const struct function_info *maximum_owner;
};

struct analysis_measurements {
	struct distribution contexts_per_function;
	struct distribution binding_environments_per_function;
	struct distribution bindings_per_environment;
	struct distribution semantic_states_per_function;
	struct distribution visibility_sets_per_function;
	struct distribution visibility_entries_per_set;
	struct distribution target_sets_per_function;
	struct distribution target_entries_per_set;
	struct distribution alias_sets_per_function;
	struct distribution alias_entries_per_set;
	struct distribution point_states_per_context;
	struct distribution states_per_analysis_point;
	struct distribution exits_per_context;
	struct distribution continuations_per_context;
	struct distribution provenance_edges_per_context;
	struct distribution locks_per_semantic_state;
	struct distribution visibility_per_semantic_state;
	struct distribution targets_per_semantic_state;
	struct distribution aliases_per_semantic_state;
	size_t lock_identities;
	size_t lock_identity_analysis_objects;
	size_t lock_identity_types[LOCK_ANALYSIS_OBJECT_PSEUDO + 1];
	size_t lock_identity_bytes;
	size_t lock_set_bytes;
	size_t visibility_set_bytes;
	size_t target_set_bytes;
	size_t alias_set_bytes;
	size_t stored_target_demand_bytes;
	size_t tracked_access_bytes;
	size_t member_demand_bytes;
	size_t stored_target_demands;
	size_t operation_family_profile_bytes;
	size_t operation_family_profiles;
	size_t operation_family_profile_entries;
	size_t operation_family_index_bytes;
	size_t operation_family_index_keys;
	size_t operation_family_index_candidates;
	size_t visibility_sets_created;
	size_t visibility_sets_reused;
	size_t semantic_state_bytes;
	size_t binding_environment_bytes;
	size_t context_bytes;
	size_t point_state_bytes;
	size_t exit_bytes;
	size_t continuation_bytes;
	size_t provenance_edge_bytes;
};

struct operation_family_index_candidate {
	avl_node_t by_profile;
	const struct operation_family_profile *profile;
	const struct call_target_set *targets;
};

struct operation_family_index_entry {
	const struct ll_type *type;
	int64_t target_offset;
	uint64_t target_length;
	avl_tree_t candidates;
	size_t candidate_count;
	avl_node_t by_key;
};

struct operation_family_index {
	avl_tree_t entries;
	size_t candidate_count;
	bool initialized;
};

struct indirect_call_observation {
	struct function_info *function;
	struct instruction *instruction;
	bool modeled;
	bool unmodeled;
	avl_node_t by_instruction;
};

struct analysis {
	struct lock_identity_collection *lock_identities;
	bool check_locks;
	struct worklist worklist;
	avl_tree_t indirect_calls;
	struct analysis_counts counts;
	struct analysis_measurements measurements;
	struct operation_family_index operation_families;
	FILE *protection_state_stream;
	uint64_t provenance_visit_generation;
};

static int
compare_indirect_call_observation(const void *left_arg, const void *right_arg)
{
	const struct indirect_call_observation *left = left_arg;
	const struct indirect_call_observation *right = right_arg;
	struct position left_pos = left->instruction->call_expr != NULL ?
	    left->instruction->call_expr->pos : left->instruction->pos;
	struct position right_pos = right->instruction->call_expr != NULL ?
	    right->instruction->call_expr->pos : right->instruction->pos;
	int result;

	result = strcmp(stream_name(left_pos.stream),
	    stream_name(right_pos.stream));
	if (result != 0)
		return (AVL_ISIGN(result));
	result = AVL_CMP(left_pos.line, right_pos.line);
	if (result != 0)
		return (result);
	result = AVL_CMP(left_pos.pos, right_pos.pos);
	if (result != 0)
		return (result);
	return (AVL_PCMP(left->instruction, right->instruction));
}

/*
 * One exact bare pointer-formal forwarding relation retained only while
 * computing transitive stored-target and tracked member demands.
 */
struct stored_target_forwarding {
	struct function_info *caller;
	struct function_info *callee;
	unsigned int caller_argument;
	unsigned int callee_argument;
};

struct stored_target_forwarding_collection {
	struct stored_target_forwarding *entries;
	size_t count;
	size_t capacity;
};

struct operation_profile_store {
	struct operation_profile_store *next;
	const void *analysis_object;
	int64_t target_offset;
	uint64_t target_length;
	const struct call_target_set *targets;
	const struct instruction *assignment;
	size_t call_generation;
};

struct operation_profile_builder {
	struct operation_profile_store *stores_head;
	struct operation_profile_store *stores_tail;
	size_t call_generation;
};

static int context_access_identity(struct analysis *,
    const struct function_context *, const struct semantic_state *,
    const struct locklint_access *,
    struct lock_identity **, bool *, bool *);
static void record_lock_identity_role(struct lock_identity *,
    const struct locklint_access *);
static int context_access_key(const struct function_context *,
    const struct semantic_state *, const struct locklint_access *,
    struct lock_identity_key *,
    enum lock_analysis_object_type *, bool *);
static int context_access_region(const struct function_context *,
    const struct semantic_state *, const struct locklint_access *,
    struct visibility_region *, bool *, bool *);
static bool identity_formal_argument(const struct function_info *,
    struct lock_identity_key, enum lock_analysis_object_type, unsigned int *);
static bool compose_caller_identity(const struct function_context *,
    struct lock_identity_key *, enum lock_analysis_object_type *);
static struct symbol *function_formal_argument(const struct function_info *,
    unsigned int);
static void collect_assumed_regions(void);
static void collect_function_demands(void);
static void collect_stored_target_demand(struct function_info *,
    struct instruction *);
static void collect_stored_target_forwarding(
    struct stored_target_forwarding_collection *, struct function_info *,
    struct instruction *);
static void collect_operation_profile_instruction(struct function_info *,
    struct operation_profile_builder *, struct instruction *);
static void operation_family_index_build(struct operation_family_index *);
static void operation_family_index_free(struct operation_family_index *);
static void propagate_stored_target_demands(
    const struct stored_target_forwarding_collection *);
static int compare_stored_target_demand_qsort(const void *, const void *);
static int compare_operation_family_entry(const void *, const void *);
static int compare_operation_family_profile(const void *, const void *);
static int compare_operation_family_index_entry(const void *, const void *);
static int compare_operation_family_index_candidate(const void *,
    const void *);
static void record_semantic_state(struct analysis *, bool);
static const char *function_name(const struct function_info *);
static struct pseudo *strip_function_pointer_casts(struct pseudo *);
static bool tracked_pointer_target(const struct function_context *,
    const struct pseudo *, const struct object_identity **);
static bool same_pseudo_expression(const struct instruction *,
    struct pseudo *, struct pseudo *, unsigned int);
static bool for_each_root_call(struct function_context *,
    provenance_root_call_f, void *);
static bool context_has_analysis_root(struct function_context *);

static bool
declared_acquisition_mode(enum locklint_declared_lock_effect effect,
    unsigned int *mode, const char **description)
{
	switch (effect) {
	case LOCKLINT_DECLARED_MUTEX_ACQUIRED:
		*mode = LOCKLINT_MODE_MUTEX;
		*description = "mutex acquisition";
		return (true);
	case LOCKLINT_DECLARED_READ_ACQUIRED:
		*mode = LOCKLINT_MODE_READER;
		*description = "read-lock acquisition";
		return (true);
	case LOCKLINT_DECLARED_WRITE_ACQUIRED:
		*mode = LOCKLINT_MODE_WRITER;
		*description = "write-lock acquisition";
		return (true);
	default:
		return (false);
	}
}

static bool
declared_transition_modes(enum locklint_declared_lock_effect effect,
    unsigned int *entry_mode, unsigned int *exit_mode,
    const char **description)
{
	switch (effect) {
	case LOCKLINT_DECLARED_LOCK_UPGRADED:
		if (entry_mode != NULL)
			*entry_mode = LOCKLINT_MODE_READER;
		if (exit_mode != NULL)
			*exit_mode = LOCKLINT_MODE_WRITER;
		if (description != NULL)
			*description = "upgrade";
		return (true);
	case LOCKLINT_DECLARED_LOCK_DOWNGRADED:
		if (entry_mode != NULL)
			*entry_mode = LOCKLINT_MODE_WRITER;
		if (exit_mode != NULL)
			*exit_mode = LOCKLINT_MODE_READER;
		if (description != NULL)
			*description = "downgrade";
		return (true);
	default:
		return (false);
	}
}

static struct instruction *
first_live_instruction(struct basic_block *block)
{
	struct instruction *instruction;

	FOR_EACH_PTR(block->insns, instruction) {
		if (instruction->bb != NULL)
			return (instruction);
	} END_FOR_EACH_PTR(instruction);
	return (NULL);
}

static struct instruction *
next_live_instruction(struct basic_block *block,
    const struct instruction *current)
{
	struct instruction *instruction;
	bool found = false;

	FOR_EACH_PTR(block->insns, instruction) {
		if (instruction->bb == NULL)
			continue;
		if (found)
			return (instruction);
		if (instruction == current)
			found = true;
	} END_FOR_EACH_PTR(instruction);
	if (!found)
		die("analysis point instruction is not in its basic block");
	return (NULL);
}

/*
 * Record one reachable point and schedule it only when newly discovered.
 * Existing point states terminate CFG cycles without another queue search.
 */
static bool
record_analysis_point(struct analysis *analysis,
    struct function_context *context, struct analysis_point point,
    const struct semantic_state *state, bool back_edge)
{
	struct point_state *point_state;
	bool existed;
	int error;

	if (back_edge) {
		bool widened;

		error = context_point_state_record_widened(context, point, state,
		    &point_state, &existed, &widened);
		if (error == 0) {
			if (widened)
				analysis->counts.competition_backedges_widened++;
			else if (existed)
				analysis->counts.competition_backedges_covered++;
		}
	} else {
		statistics.cfg_point_states_find++;
		error = context_point_state_record(context, point, state,
		    &point_state, &existed);
	}
	if (error != 0)
		die("cannot record analysis point: %s", strerror(error));
	if (existed) {
		analysis->counts.point_states_reused++;
		return (false);
	}

	analysis->counts.point_states_created++;
	if (!worklist_point_state_enqueue(&analysis->worklist, point_state))
		die("new analysis point was already queued");
	return (true);
}

static void
record_point(struct analysis *analysis, struct function_context *context,
    struct basic_block *block, struct instruction *instruction,
    const struct semantic_state *state, bool back_edge)
{
	struct analysis_point point = {
		.block = block,
		.next_instruction = instruction
	};

	record_analysis_point(analysis, context, point, state, back_edge);
}

static void
record_semantic_state(struct analysis *analysis, bool existed)
{
	if (existed)
		analysis->counts.semantic_states_reused++;
	else
		analysis->counts.semantic_states_created++;
}

static const struct semantic_state *
apply_competition_event(struct analysis *analysis,
    struct point_state *point_state)
{
	enum locklint_execution_kind kind;
	struct semantic_state *state;
	bool existed;
	int adjustment;
	int error;

	kind = locklint_get_execution_annotation(
	    point_state->point.next_instruction);
	if (kind == LOCKLINT_EXECUTION_COMPETITION)
		adjustment = 1;
	else if (kind == LOCKLINT_EXECUTION_NO_COMPETITION)
		adjustment = -1;
	else
		return (point_state->state);
	statistics.competition_transition_semantic_states_find++;
	error = context_state_adjust_competition(point_state->context->function,
	    point_state->state, adjustment, &state, &existed);
	if (error != 0)
		die("cannot apply competition transition: %s", strerror(error));
	record_semantic_state(analysis, existed);
	analysis->counts.competition_transitions_applied++;
	return (state);
}

struct visibility_transition {
	struct analysis *analysis;
	struct point_state *point_state;
	const struct semantic_state *state;
	enum semantic_visibility visibility;
};

/*
 * Translate one source operand through the active caller bindings and apply
 * it immediately.  Visibility sets are expected to contain zero to four
 * entries, so the context layer's sorted flat-array copy is cheaper than
 * building an auxiliary indexed collection for a marker's operands.
 */
static void
apply_visibility_target(const struct locklint_access *access,
    const struct expression *expr, void *data_arg)
{
	struct visibility_transition *data = data_arg;
	struct visibility_region region;
	struct semantic_state *state;
	bool available;
	bool composed;
	bool existed;
	int error;

	(void) expr;
	if (access == NULL) {
		data->analysis->counts.visibility_transitions_unresolved++;
		return;
	}
	error = context_access_region(data->point_state->context, data->state,
	    access, &region, &available, &composed);
	if (error != 0)
		die("cannot identify visibility target: %s", strerror(error));
	if (!available) {
		data->analysis->counts.visibility_transitions_unresolved++;
		return;
	}
	if (composed)
		data->analysis->counts.binding_identities_composed++;
	statistics.visibility_transition_semantic_states_find++;
	error = context_state_set_visibility(
	    data->point_state->context->function, data->state, region,
	    data->visibility, &state, &existed);
	if (error != 0)
		die("cannot apply visibility transition: %s", strerror(error));
	record_semantic_state(data->analysis, existed);
	if (state == data->state)
		data->analysis->counts.visibility_transitions_deferred++;
	else
		data->analysis->counts.visibility_transitions_applied++;
	data->state = state;
}

/*
 * A wait exemption permits an existing claim; it neither requires nor creates
 * one.  An unheld identity is a no-op, with no permission retained for a later
 * acquisition.  Reader and writer modes are unchanged.
 */
static const struct semantic_state *
apply_wait_exemption_event(struct analysis *analysis,
    struct point_state *point_state, const struct semantic_state *current)
{
	struct locklint_access access;
	struct lock_identity *identity;
	struct semantic_state *state;
	unsigned int flags;
	bool composed;
	bool enable;
	bool existed;
	int error;

	if (!locklint_get_wait_exemption(
	    point_state->context->function->tu,
	    point_state->point.next_instruction, &enable, &access))
		return (current);
	if (access.root == NULL) {
		analysis->counts.wait_exemption_transitions_unresolved++;
		return (current);
	}
	error = context_access_identity(analysis, point_state->context, current,
	    &access, &identity, &existed, &composed);
	if (error != 0)
		die("cannot identify wait exemption lock: %s", strerror(error));
	if (composed)
		analysis->counts.binding_identities_composed++;
	flags = context_state_lock_flags(current, identity);
	if (context_state_lock_modes(current, identity) == 0 ||
	    (enable &&
	    (flags & SEMANTIC_LOCK_HELD_DURING_WAIT_EXEMPT) != 0) ||
	    (!enable &&
	    (flags & SEMANTIC_LOCK_HELD_DURING_WAIT_EXEMPT) == 0)) {
		analysis->counts.wait_exemption_transitions_deferred++;
		return (current);
	}
	if (enable)
		flags |= SEMANTIC_LOCK_HELD_DURING_WAIT_EXEMPT;
	else
		flags &= ~SEMANTIC_LOCK_HELD_DURING_WAIT_EXEMPT;
	error = context_state_set_lock_flags(point_state->context->function,
	    current, identity, flags, &state, &existed);
	if (error != 0)
		die("cannot apply wait exemption: %s", strerror(error));
	record_semantic_state(analysis, existed);
	analysis->counts.wait_exemption_transitions_applied++;
	return (state);
}

static const struct semantic_state *
apply_visibility_event(struct analysis *analysis,
    struct point_state *point_state)
{
	enum locklint_execution_kind kind;
	struct visibility_transition transition = {
		.analysis = analysis,
		.point_state = point_state,
		.state = apply_wait_exemption_event(analysis, point_state,
		    apply_competition_event(analysis, point_state))
	};

	kind = locklint_get_execution_annotation(
	    point_state->point.next_instruction);
	if (kind == LOCKLINT_EXECUTION_INVISIBLE)
		transition.visibility = SEMANTIC_VISIBILITY_INVISIBLE;
	else if (kind == LOCKLINT_EXECUTION_VISIBLE)
		transition.visibility = SEMANTIC_VISIBILITY_VISIBLE;
	else
		return (transition.state);
	(void) locklint_for_each_visibility_target(
	    point_state->context->function->tu,
	    point_state->point.next_instruction, apply_visibility_target,
	    &transition);
	return (transition.state);
}

struct exit_mapping {
	struct analysis *analysis;
	const struct function_context *caller_context;
	const struct binding_environment *bindings;
	const struct context_exit *exit;
	const struct continuation *continuation;
	size_t filtered;
};

static bool
binding_contains_analysis_object(const struct binding_environment *bindings,
    const void *analysis_object)
{
	size_t index;

	for (index = 0; index < bindings->count; index++) {
		if (bindings->entries[index].actual_identity->
		    key.analysis_object == analysis_object)
			return (true);
	}
	for (index = 0; index < bindings->derived_count; index++) {
		if (bindings->derived_entries[index].actual_identity->
		    key.analysis_object == analysis_object)
			return (true);
	}
	return (false);
}

/*
 * Recognize the same constant pointer offsets as call arguments.  Only
 * displacements from a formal have a caller binding to compose.  Leave
 * other return values, including callee-local objects, in their own
 * coordinates.
 */
static bool
returned_formal_offset(struct pseudo *value, struct lock_identity_key *key)
{
	struct locklint_access access = { 0 };

	if (value->type != PSEUDO_REG || value->def == NULL ||
	    (value->def->opcode != OP_ADD && value->def->opcode != OP_SUB) ||
	    !is_ptr_type(value->def->type))
		return (false);
	locklint_set_access_address(&access, value, 0);
	if (access.address_base == NULL ||
	    access.address_base->type != PSEUDO_ARG)
		return (false);
	key->analysis_object = access.address_base;
	key->target_offset = access.address_offset;
	return (true);
}

static const struct lock_identity *
returned_value_identity(const struct exit_mapping *mapping)
{
	struct pseudo *value = strip_function_pointer_casts(
	    mapping->exit->return_value);
	const struct lock_identity *identity;
	struct lock_identity *constant;
	struct lock_identity_key key;
	bool existed;
	int error;

	if (value == NULL)
		return (NULL);
	identity = context_state_alias(mapping->exit->state, value);
	if (identity != NULL)
		return (identity);
	if (value->type == PSEUDO_VAL) {
		error = lock_identity_intern(mapping->analysis->lock_identities,
		    (struct lock_identity_key) {
			.analysis_object = value,
			.target_offset = 0
		    }, LOCK_ANALYSIS_OBJECT_PSEUDO, &constant, &existed);
		if (error != 0)
			die("cannot identify returned constant: %s",
			    strerror(error));
		if (existed)
			mapping->analysis->counts.lock_identities_reused++;
		else
			mapping->analysis->counts.lock_identities_created++;
		return (constant);
	}
	if (returned_formal_offset(value, &key)) {
		enum lock_analysis_object_type type =
		    LOCK_ANALYSIS_OBJECT_PSEUDO;
		struct lock_identity *derived;

		if (!compose_caller_identity(mapping->continuation->
		    callee_context, &key, &type))
			return (NULL);
		error = lock_identity_intern(mapping->analysis->lock_identities,
		    key, type, &derived, &existed);
		if (error != 0)
			die("cannot identify returned pointer: %s",
			    strerror(error));
		if (existed)
			mapping->analysis->counts.lock_identities_reused++;
		else
			mapping->analysis->counts.lock_identities_created++;
		return (derived);
	}
	if (value->type != PSEUDO_ARG || value->nr == 0)
		return (NULL);
	return (binding_environment_lookup(mapping->bindings, value->nr - 1));
}

static const struct lock_identity *
returned_bound_identity(const struct exit_mapping *mapping)
{
	const struct lock_identity *identity =
	    returned_value_identity(mapping);

	if (identity == NULL)
		return (NULL);
	if (identity->analysis_object_type ==
	    LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY ||
	    binding_contains_analysis_object(mapping->bindings,
	    identity->key.analysis_object))
		return (identity);
	return (NULL);
}

static bool
pseudo_feeds_condition(struct pseudo *pseudo, unsigned int depth)
{
	struct pseudo_user *user;

	if (pseudo == NULL || depth > 32 || !has_use_list(pseudo))
		return (false);
	FOR_EACH_PTR(pseudo->users, user) {
		struct instruction *instruction = user->insn;

		if (instruction->opcode == OP_CBR &&
		    instruction->cond == pseudo)
			return (true);
		if (instruction->opcode == OP_PTRCAST &&
		    instruction->src == pseudo &&
		    pseudo_feeds_condition(instruction->target, depth + 1))
			return (true);
		if (instruction->opcode == OP_PHISOURCE &&
		    instruction->phi_src == pseudo) {
			struct instruction *phi;

			FOR_EACH_PTR(instruction->phi_users, phi) {
				if (pseudo_feeds_condition(phi->target,
				    depth + 1))
					return (true);
			} END_FOR_EACH_PTR(phi);
		}
	} END_FOR_EACH_PTR(user);
	return (false);
}

static const struct lock_identity *
returned_caller_alias(const struct exit_mapping *mapping)
{
	const struct lock_identity *identity =
	    returned_value_identity(mapping);

	if (identity == NULL)
		return (NULL);
	if (identity->analysis_object_type == LOCK_ANALYSIS_OBJECT_PSEUDO) {
		const struct pseudo *pseudo = identity->key.analysis_object;

		if (pseudo->type == PSEUDO_VAL)
			return (identity);
	}
	return (returned_bound_identity(mapping));
}

static bool
map_return_lock(const struct lock_identity *lock,
    const struct lock_identity **result, void *data)
{
	struct exit_mapping *mapping = data;
	struct lock_identity_key key;
	struct lock_identity *mapped;
	struct pseudo *return_value = mapping->exit->return_value;
	struct pseudo *call_result = mapping->continuation->call_result;
	const struct lock_identity *returned =
	    returned_value_identity(mapping);
	bool conflicted;
	bool existed;
	int error;

	if (lock->analysis_object_type ==
	    LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY) {
		*result = lock;
		return (true);
	}
	if (binding_contains_analysis_object(mapping->bindings,
	    lock->key.analysis_object)) {
		*result = lock;
		return (true);
	}
	if (lock->analysis_object_type == LOCK_ANALYSIS_OBJECT_PSEUDO &&
	    return_value != NULL && return_value->type != PSEUDO_VOID &&
	    call_result != NULL && call_result->type != PSEUDO_VOID &&
	    ((returned != NULL &&
	    lock->key.analysis_object == returned->key.analysis_object) ||
	    same_pseudo_expression(NULL,
	    (struct pseudo *)lock->key.analysis_object, return_value, 0))) {
		key = lock->key;
		key.analysis_object = call_result;
		error = lock_identity_intern(mapping->analysis->lock_identities,
		    key, LOCK_ANALYSIS_OBJECT_PSEUDO, &mapped, &existed);
		if (error != 0)
			die("cannot map returned lock identity: %s",
			    strerror(error));
		if (existed)
			mapping->analysis->counts.lock_identities_reused++;
		else
			mapping->analysis->counts.lock_identities_created++;
		conflicted = mapped->role_conflict;
		if (lock_identity_copy_role(mapped, lock))
			statistics.lock_identity_roles_recorded++;
		else if (!conflicted && mapped->role_conflict)
			statistics.lock_identity_role_conflicts++;
		*result = mapped;
		return (true);
	}
	mapping->filtered++;
	return (false);
}

/*
 * Visibility effects are recorded on eagerly composed actual identities.
 * Normalize an unbound root formal's lowered argument pseudo back to the
 * source formal used by caller-side access regions.  Other actuals and
 * globals already use caller-visible coordinates.
 */
static bool
return_visibility_region(const struct visibility_region *source,
    struct visibility_region *result, void *data)
{
	struct exit_mapping *mapping = data;
	size_t index;

	*result = *source;
	for (index = 0; index < mapping->bindings->count; index++) {
		const struct lock_identity *actual =
		    mapping->bindings->entries[index].actual_identity;
		struct symbol *formal;
		unsigned int argument;

		if (actual->key.analysis_object != source->analysis_object)
			continue;
		if (identity_formal_argument(mapping->caller_context->function,
		    actual->key, actual->analysis_object_type, &argument) &&
		    binding_environment_lookup(
		    mapping->caller_context->bindings, argument) == NULL &&
		    (formal = function_formal_argument(
		    mapping->caller_context->function, argument)) != NULL)
			result->analysis_object = formal;
		return (true);
	}
	return (true);
}

static void
record_reactivation(struct analysis *analysis,
    struct continuation *continuation)
{
	const struct context_exit *exit;

	while ((exit =
	    dependency_continuation_next_exit(continuation)) != NULL) {
		bool same_translation_unit =
		    continuation->caller_context->function->tu ==
		    continuation->callee_context->function->tu;
		struct exit_mapping mapping = {
			.analysis = analysis,
			.caller_context = continuation->caller_context,
			.bindings = continuation->callee_bindings,
			.exit = exit,
			.continuation = continuation
		};
		struct semantic_state *mapped_state;
		struct point_state *point_state;
		bool state_existed;
		bool existed;
		int error;

		statistics.call_exit_semantic_states_find++;
		error = context_state_map_exit(
		    continuation->caller_context->function,
		    continuation->caller_state,
		    continuation->callee_context->entry_state, exit->state,
		    map_return_lock, &mapping,
		    same_translation_unit ? return_visibility_region : NULL,
		    &mapping, &mapped_state, &state_existed);
		if (error != 0)
			die("cannot map context exit: %s", strerror(error));
		record_semantic_state(analysis, state_existed);
		{
			const struct lock_identity *returned =
			    returned_caller_alias(&mapping);

			if (returned != NULL &&
			    returned->analysis_object_type ==
			    LOCK_ANALYSIS_OBJECT_PSEUDO &&
			    ((const struct pseudo *)returned->key.
			    analysis_object)->type == PSEUDO_VAL &&
			    !pseudo_feeds_condition(
			    continuation->call_result, 0))
				returned = NULL;
			if (returned != NULL &&
			    continuation->call_result != NULL &&
			    continuation->call_result->type != PSEUDO_VOID) {
				struct semantic_state *aliased_state;

				statistics.call_exit_semantic_states_find++;
				error = context_state_set_alias(
				    continuation->caller_context->function,
				    mapped_state, continuation->call_result,
				    returned, &aliased_state, &state_existed);
				if (error != 0)
					die("cannot bind call result identity: %s",
					    strerror(error));
				record_semantic_state(analysis, state_existed);
				mapped_state = aliased_state;
			}
		}
		analysis->counts.return_states_mapped++;
		analysis->counts.return_locks_filtered += mapping.filtered;
		error = dependency_continuation_apply_exit(continuation, exit,
		    mapped_state, &analysis->worklist,
		    &point_state, &existed);
		if (error != 0)
			die("cannot apply context exit: %s", strerror(error));
		analysis->counts.reactivations++;
		if (existed)
			analysis->counts.point_states_reused++;
		else
			analysis->counts.point_states_created++;
	}
}

/*
 * Publish a newly observed exit, then make it available to every waiting
 * caller.  Duplicate publication adds no generation and therefore no work.
 */
static void
publish_exit(struct analysis *analysis, struct point_state *point_state)
{
	struct context_exit *exit;
	bool existed;
	int error;

	error = dependency_exit_publish(point_state->context, point_state->state,
	    point_state->point.next_instruction->src, &exit, &existed);
	if (error != 0)
		die("cannot publish context exit: %s", strerror(error));
	if (existed) {
		analysis->counts.exits_reused++;
		return;
	}
	analysis->counts.exits_created++;

	{
		struct continuation *continuation;

		statistics.exit_publication_continuations_enum++;
		for (continuation = dependency_continuation_first(
		    point_state->context); continuation != NULL;
		    continuation = dependency_continuation_next(
		    point_state->context, continuation))
			record_reactivation(analysis, continuation);
	}
}

/*
 * Apply one unconditional lock event.  A definite reacquisition of an
 * already-held mutex has no executable successor, but its input point remains
 * available to the diagnostic pass.
 */
static const struct semantic_state *
apply_lock_event(struct analysis *analysis, struct point_state *point_state)
{
	struct locklint_access access = { 0 };
	struct lock_identity *identity;
	struct semantic_state *state;
	enum locklint_lock_action action;
	enum locklint_lock_mode mode;
	bool composed;
	bool existed;
	int error;

	action = locklint_get_lock_action(point_state->context->function->tu,
	    point_state->point.next_instruction, &access, &mode);
	if (action == LOCKLINT_LOCK_NONE)
		return (point_state->state);
	if (access.root == NULL) {
		analysis->counts.lock_identities_unresolved++;
		return (point_state->state);
	}
	error = context_access_identity(analysis, point_state->context,
	    point_state->state, &access, &identity, &existed, &composed);
	if (error != 0)
		die("cannot identify lock event: %s", strerror(error));
	if (composed)
		analysis->counts.binding_identities_composed++;
	if (existed)
		analysis->counts.lock_identities_reused++;
	else
		analysis->counts.lock_identities_created++;
	record_lock_identity_role(identity, &access);
	locklint_order_classify_identity(identity, &access);
	if (action != LOCKLINT_LOCK_ACQUIRE &&
	    action != LOCKLINT_LOCK_RELEASE &&
	    action != LOCKLINT_LOCK_DOWNGRADE &&
	    action != LOCKLINT_LOCK_WAIT) {
		analysis->counts.lock_transitions_deferred++;
		return (point_state->state);
	}
	if (action == LOCKLINT_LOCK_ACQUIRE &&
	    mode == LOCKLINT_MODE_MUTEX &&
	    context_state_lock_modes(point_state->state, identity) ==
	    LOCKLINT_MODE_MUTEX) {
		analysis->counts.lock_transitions_applied++;
		return (NULL);
	}
	statistics.lock_transition_semantic_states_find++;
	error = context_state_set_lock(point_state->context->function,
	    point_state->state, identity,
	    action == LOCKLINT_LOCK_ACQUIRE ? mode :
	    action == LOCKLINT_LOCK_DOWNGRADE ? LOCKLINT_MODE_READER :
	    action == LOCKLINT_LOCK_WAIT ? LOCKLINT_MODE_MUTEX : 0,
	    &state, &existed);
	if (error != 0)
		die("cannot apply lock event: %s", strerror(error));
	record_semantic_state(analysis, existed);
	analysis->counts.lock_transitions_applied++;
	return (state);
}

static struct symbol *
function_type(const struct function_info *function)
{
	struct symbol *type = function->ep->name->ctype.base_type;

	while (type != NULL && type->type == SYM_NODE)
		type = type->ctype.base_type;
	return (type != NULL && type->type == SYM_FN ? type : NULL);
}

static bool
formal_is_pointer(const struct symbol *formal)
{
	const struct symbol *type = formal->ctype.base_type;

	while (type != NULL && type->type == SYM_NODE)
		type = type->ctype.base_type;
	return (type != NULL && type->type == SYM_PTR);
}

static bool
function_pointer_type(const struct symbol *type)
{
	while (type != NULL && type->type == SYM_NODE)
		type = type->ctype.base_type;
	if (type == NULL || type->type != SYM_PTR)
		return (false);
	type = type->ctype.base_type;
	while (type != NULL && type->type == SYM_NODE)
		type = type->ctype.base_type;
	return (type != NULL && type->type == SYM_FN);
}

static bool
formal_is_function_pointer(const struct symbol *formal)
{
	return (function_pointer_type(formal->ctype.base_type));
}

static bool
identity_formal_argument(const struct function_info *function,
    struct lock_identity_key key,
    enum lock_analysis_object_type object_type, unsigned int *argument)
{
	struct symbol *formal;
	struct symbol *type;
	unsigned int current = 0;

	if (object_type == LOCK_ANALYSIS_OBJECT_PSEUDO) {
		const struct pseudo *pseudo = key.analysis_object;

		if (pseudo->type != PSEUDO_ARG || pseudo->nr == 0)
			return (false);
		*argument = pseudo->nr - 1;
		return (true);
	}
	if (object_type != LOCK_ANALYSIS_OBJECT_SYMBOL)
		return (false);
	type = function_type(function);
	if (type == NULL)
		return (false);
	FOR_EACH_PTR(type->arguments, formal) {
		if (formal == key.analysis_object) {
			*argument = current;
			return (true);
		}
		current++;
	} END_FOR_EACH_PTR(formal);
	return (false);
}

static struct symbol *
function_formal_argument(const struct function_info *function,
    unsigned int argument)
{
	struct symbol *formal;
	struct symbol *type = function_type(function);
	unsigned int current = 0;

	if (type == NULL)
		return (NULL);
	FOR_EACH_PTR(type->arguments, formal) {
		if (current++ == argument)
			return (formal);
	} END_FOR_EACH_PTR(formal);
	return (NULL);
}

static int
function_access_coordinates(const struct function_info *function,
    const struct locklint_access *access, struct lock_identity_key *key,
    enum lock_analysis_object_type *object_type)
{
	struct symbol *formal;
	unsigned int argument;
	int error;

	error = lock_identity_key_from_access(access, key, object_type);
	if (error != 0)
		return (error);
	if (identity_formal_argument(function, *key, *object_type, &argument) &&
	    (formal = function_formal_argument(function, argument)) != NULL) {
		key->analysis_object = formal;
		*object_type = LOCK_ANALYSIS_OBJECT_SYMBOL;
	}
	return (0);
}

static bool
region_contains(struct visibility_region container,
    struct visibility_region contained)
{
	uint64_t relative;

	if (container.analysis_object != contained.analysis_object ||
	    contained.target_offset < container.target_offset)
		return (false);
	relative = (uint64_t)contained.target_offset -
	    (uint64_t)container.target_offset;
	return (relative <= container.target_length &&
	    contained.target_length <= container.target_length - relative);
}

static bool
map_assumed_key_to_context(const struct function_context *context,
    struct lock_identity_key source,
    enum lock_analysis_object_type source_type,
    struct lock_identity_key *result,
    enum lock_analysis_object_type *result_type)
{
	const struct lock_identity *actual;
	unsigned int argument;

	*result = source;
	*result_type = source_type;
	if (!identity_formal_argument(context->function, source, source_type,
	    &argument))
		return (true);
	actual = binding_environment_lookup(context->bindings, argument);
	if (actual == NULL)
		return (true);
	if ((source.target_offset > 0 &&
	    actual->key.target_offset >
	    INT64_MAX - source.target_offset) ||
	    (source.target_offset < 0 &&
	    actual->key.target_offset <
	    INT64_MIN - source.target_offset))
		die("assumed-region binding offset is out of range");
	result->analysis_object = actual->key.analysis_object;
	result->target_offset =
	    actual->key.target_offset + source.target_offset;
	*result_type = actual->analysis_object_type;
	return (true);
}

static bool
map_assumed_region_to_context(const struct function_context *context,
    const struct assumed_region *assumed, struct visibility_region *region)
{
	struct lock_identity_key key = {
		.analysis_object = assumed->region.analysis_object,
		.target_offset = assumed->region.target_offset
	};
	enum lock_analysis_object_type object_type;

	if (!map_assumed_key_to_context(context, key, assumed->object_type,
	    &key, &object_type))
		return (false);
	(void) object_type;
	*region = assumed->region;
	region->analysis_object = key.analysis_object;
	region->target_offset = key.target_offset;
	return (true);
}

/*
 * Replace a caller-relative formal identity with the corresponding incoming
 * actual identity.  Relative coordinates compose without changing the
 * opaque analysis object.
 */
static bool
compose_caller_identity(const struct function_context *caller,
    struct lock_identity_key *key,
    enum lock_analysis_object_type *object_type)
{
	const struct lock_identity *actual;
	int64_t relative_offset = key->target_offset;
	int64_t actual_offset;
	unsigned int argument;

	if (!identity_formal_argument(caller->function, *key, *object_type,
	    &argument))
		return (false);
	actual = binding_environment_lookup(caller->bindings, argument);
	if (actual == NULL)
		return (false);
	actual_offset = actual->key.target_offset;
	if ((relative_offset > 0 &&
	    actual_offset > INT64_MAX - relative_offset) ||
	    (relative_offset < 0 &&
	    actual_offset < INT64_MIN - relative_offset))
		die("composed binding offset is out of range");
	key->analysis_object = actual->key.analysis_object;
	key->target_offset = actual_offset + relative_offset;
	*object_type = actual->analysis_object_type;
	return (true);
}

static bool
compose_state_alias(const struct semantic_state *state,
    struct lock_identity_key *key,
    enum lock_analysis_object_type *object_type)
{
	const struct lock_identity *target;
	int64_t relative_offset;
	int64_t target_offset;

	if (*object_type != LOCK_ANALYSIS_OBJECT_PSEUDO)
		return (false);
	target = context_state_alias(state, key->analysis_object);
	if (target == NULL)
		return (false);
	relative_offset = key->target_offset;
	target_offset = target->key.target_offset;
	if ((relative_offset > 0 &&
	    target_offset > INT64_MAX - relative_offset) ||
	    (relative_offset < 0 &&
	    target_offset < INT64_MIN - relative_offset))
		die("composed return alias offset is out of range");
	key->analysis_object = target->key.analysis_object;
	key->target_offset = target_offset + relative_offset;
	*object_type = target->analysis_object_type;
	return (true);
}

static int
context_identity_intern(struct analysis *analysis,
    const struct function_context *context, const struct semantic_state *state,
    struct lock_identity_key key,
    enum lock_analysis_object_type object_type,
    struct lock_identity **identity, bool *existed, bool *composed)
{
	*composed = compose_caller_identity(context, &key, &object_type);
	if (compose_state_alias(state, &key, &object_type))
		*composed = true;
	return (lock_identity_intern(analysis->lock_identities, key,
	    object_type, identity, existed));
}

/*
 * Use one function-local identity for structurally equivalent derived lock
 * expressions.  Explicitly replaced pointer values remain distinct pseudos.
 */
static void
canonicalize_derived_key(const struct function_info *function,
    struct lock_identity_key *key,
    enum lock_analysis_object_type object_type)
{
	size_t index;

	if (object_type != LOCK_ANALYSIS_OBJECT_PSEUDO)
		return;
	for (index = 0; index < function->derived_protector_count; index++) {
		const struct lock_identity_key *candidate =
		    &function->derived_protectors[index];

		if (candidate->target_offset == key->target_offset &&
		    same_pseudo_expression(NULL,
		    (struct pseudo *)candidate->analysis_object,
		    (struct pseudo *)key->analysis_object, 0)) {
			*key = *candidate;
			return;
		}
	}
}

static int
context_access_key(const struct function_context *context,
    const struct semantic_state *state, const struct locklint_access *access,
    struct lock_identity_key *key,
    enum lock_analysis_object_type *object_type, bool *composed)
{
	const struct lock_identity *derived;
	int error;

	if (context->kind == FUNCTION_CONTEXT_EFFECT_CONTRACT) {
		error = function_access_coordinates(context->function, access,
		    key, object_type);
	} else {
		error = lock_identity_key_from_access(access, key, object_type);
	}
	if (error != 0)
		return (error);
	canonicalize_derived_key(context->function, key, *object_type);
	derived = binding_environment_lookup_derived(context->bindings, *key);
	if (derived != NULL) {
		*key = derived->key;
		*object_type = derived->analysis_object_type;
		*composed = true;
		return (0);
	}
	*composed = compose_caller_identity(context, key, object_type);
	if (compose_state_alias(state, key, object_type))
		*composed = true;
	return (0);
}

/*
 * Translate an access to the canonical object and byte range used by the
 * active caller context.  Unsized accesses remain conservatively visible.
 */
static int
context_access_region(const struct function_context *context,
    const struct semantic_state *state, const struct locklint_access *access,
    struct visibility_region *region, bool *available, bool *composed)
{
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	struct symbol *formal;
	uint64_t length;
	unsigned int argument;
	int error;

	*available = false;
	*composed = false;
	if (!locklint_access_size(access, &length))
		return (0);
	error = context_access_key(context, state, access, &key, &object_type,
	    composed);
	if (error != 0)
		return (error);
	if (identity_formal_argument(context->function, key, object_type,
	    &argument) &&
	    binding_environment_lookup(context->bindings, argument) == NULL &&
	    (formal = function_formal_argument(context->function,
	    argument)) != NULL)
		key.analysis_object = formal;
	*region = (struct visibility_region) {
		.analysis_object = key.analysis_object,
		.target_offset = key.target_offset,
		.target_length = length
	};
	*available = true;
	return (0);
}

static int
context_access_identity(struct analysis *analysis,
    const struct function_context *context,
    const struct semantic_state *state,
    const struct locklint_access *access, struct lock_identity **identity,
    bool *existed, bool *composed)
{
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	int error;

	error = context_access_key(context, state, access, &key, &object_type,
	    composed);
	if (error != 0)
		return (error);
	error = lock_identity_intern(analysis->lock_identities, key,
	    object_type, identity, existed);
	return (error);
}

static void
record_lock_identity_role(struct lock_identity *identity,
    const struct locklint_access *access)
{
	const struct type_member *prior;
	const struct type_member *role =
	    type_member_lookup_exact(access->member);

	if (role == NULL || identity->role_conflict)
		return;
	prior = identity->role;
	if (lock_identity_record_role(identity, role))
		statistics.lock_identity_roles_recorded++;
	else if (prior != NULL && prior != role && identity->role_conflict)
		statistics.lock_identity_role_conflicts++;
}

static struct pseudo *
call_argument_pseudo(const struct instruction *insn, unsigned int index)
{
	struct pseudo *pseudo;
	struct pseudo_list *arguments = insn->arguments;
	unsigned int current = 0;

	FOR_EACH_PTR(arguments, pseudo) {
		if (current++ == index)
			return (pseudo);
	} END_FOR_EACH_PTR(pseudo);
	return (NULL);
}

static struct pseudo *
strip_function_pointer_casts(struct pseudo *pseudo)
{
	while (pseudo != NULL && pseudo->type == PSEUDO_REG &&
	    pseudo->def != NULL && pseudo->def->opcode == OP_PTRCAST)
		pseudo = pseudo->def->src;
	return (pseudo);
}

static const struct call_target_set *
state_value_targets(const struct function_context *context,
    const struct semantic_state *state, struct pseudo *pseudo)
{
	struct locklint_access access;
	struct visibility_region region;
	bool available;
	bool composed;
	int error;

	pseudo = strip_function_pointer_casts(pseudo);
	if (pseudo == NULL)
		return (NULL);
	if (pseudo->type == PSEUDO_SYM && pseudo->sym != NULL)
		return (callgraph_symbol_targets(context->function, pseudo->sym));
	if (pseudo->type == PSEUDO_ARG && pseudo->nr != 0)
		return (binding_environment_lookup_targets(context->bindings,
		    pseudo->nr - 1));
	if (pseudo->type != PSEUDO_REG || pseudo->def == NULL ||
	    pseudo->def->opcode != OP_LOAD ||
	    !locklint_get_instruction_access(context->function->tu,
	    pseudo->def, &access))
		return (NULL);
	error = context_access_region(context, state, &access, &region,
	    &available, &composed);
	if (error != 0)
		die("cannot identify function-pointer load: %s",
		    strerror(error));
	if (!available)
		return (NULL);
	return (context_state_targets(state, region));
}

static const struct call_target_set *
call_argument_targets(const struct function_context *caller,
    const struct semantic_state *state, const struct instruction *insn,
    unsigned int index)
{
	return (state_value_targets(caller, state,
	    call_argument_pseudo(insn, index)));
}

/*
 * Resolve only values admitted by discriminant semantics: a literal constant,
 * or a caller formal which already has an exact discriminant binding.
 */
static bool
call_argument_constant(const struct function_context *caller,
    const struct instruction *insn, unsigned int index, long long *value)
{
	struct pseudo *pseudo = call_argument_pseudo(insn, index);

	if (pseudo == NULL)
		return (false);
	if (pseudo->type == PSEUDO_VAL) {
		*value = pseudo->value;
		return (true);
	}
	if (pseudo->type == PSEUDO_ARG && pseudo->nr != 0) {
		return (binding_environment_lookup_constant(caller->bindings,
		    pseudo->nr - 1, value));
	}
	return (false);
}

/*
 * Return the unique operation profile produced by one exact direct call
 * result.  Pointer casts preserve the value; memory and merged values require
 * separate provenance support.
 */
static const struct operation_family_profile *
operation_profile_from_value(const struct function_context *context,
    struct pseudo *pseudo)
{
	struct function_info *callee;

	pseudo = strip_function_pointer_casts(pseudo);
	if (pseudo == NULL || pseudo->type != PSEUDO_REG ||
	    pseudo->def == NULL || pseudo->def->opcode != OP_CALL ||
	    (callee = callgraph_callee(context->function, pseudo->def)) == NULL ||
	    callee->operation_family_profile_count != 1)
		return (NULL);
	return (avl_first(&callee->operation_family_profiles));
}

static const struct call_target_set *
operation_profile_member_targets(const struct function_context *context,
    const struct instruction *insn)
{
	const struct operation_family_profile *profile;
	struct operation_family_entry lookup;
	struct operation_family_entry *entry;
	struct locklint_access access;
	struct pseudo *function;
	uint64_t length;

	if (insn == NULL || insn->opcode != OP_CALL ||
	    (function = strip_function_pointer_casts(insn->func)) == NULL ||
	    function->type != PSEUDO_REG || function->def == NULL ||
	    function->def->opcode != OP_LOAD ||
	    !locklint_get_instruction_access(context->function->tu,
	    function->def, &access) ||
	    (profile = operation_profile_from_value(context,
	    access.address_base)) == NULL ||
	    !locklint_access_size(&access, &length))
		return (NULL);
	lookup = (struct operation_family_entry) {
		.target_offset = access.address_offset,
		.target_length = length
	};
	entry = avl_find((avl_tree_t *)&profile->entries, &lookup, NULL);
	return (entry != NULL ? entry->targets : NULL);
}

static const struct call_target_set *
context_call_targets(const struct function_context *context,
    const struct semantic_state *state, const struct instruction *insn)
{
	const struct call_target_set *targets;
	struct pseudo *pseudo;

	targets = callgraph_targets(context->function, insn);
	if (targets != NULL)
		return (targets);
	if (insn == NULL || insn->opcode != OP_CALL)
		return (NULL);
	pseudo = strip_function_pointer_casts(insn->func);
	/*
	 * The callgraph has already resolved direct symbols and cached both
	 * successful and unsuccessful results for this instruction.  Retrying a
	 * direct symbol here would repeat global identity lookup for every caller
	 * context.  Only formal and loaded function pointers can contribute
	 * context-dependent targets.
	 */
	if (pseudo == NULL || pseudo->type == PSEUDO_SYM)
		return (NULL);
	targets = state_value_targets(context, state, pseudo);
	return (targets != NULL ? targets :
	    operation_profile_member_targets(context, insn));
}

/*
 * Return whether one exact retained expression depends on a formal argument.
 * Only operations also accepted by the call-side structural matcher qualify.
 */
static bool
pseudo_uses_formal(struct pseudo *pseudo, unsigned int depth)
{
	struct instruction *def;

	if (pseudo == NULL || depth > 32)
		return (false);
	if (pseudo->type == PSEUDO_ARG)
		return (pseudo->nr != 0);
	if (pseudo->type != PSEUDO_REG || pseudo->def == NULL)
		return (false);
	def = pseudo->def;
	switch (def->opcode) {
	case OP_PTRCAST:
	case OP_ZEXT:
	case OP_SEXT:
	case OP_LOAD:
		return (pseudo_uses_formal(def->src, depth + 1));
	case OP_ADD:
	case OP_SUB:
	case OP_MUL:
		return (pseudo_uses_formal(def->src1, depth + 1) ||
		    pseudo_uses_formal(def->src2, depth + 1));
	default:
		return (false);
	}
}

static struct pseudo *
phi_edge_source(struct instruction *phi,
    const struct basic_block *parent)
{
	struct pseudo *operand;

	FOR_EACH_PTR(phi->phi_list, operand) {
		struct instruction *source;

		if (operand == NULL || (source = operand->def) == NULL ||
		    source->opcode != OP_PHISOURCE)
			continue;
		if (source->bb == parent ||
		    (source->phi_src != NULL &&
		    source->phi_src->type == PSEUDO_REG &&
		    source->phi_src->def != NULL &&
		    source->phi_src->def->bb == parent))
			return (source->phi_src);
	} END_FOR_EACH_PTR(operand);
	return (NULL);
}

static bool
phi_feeds_return(const struct function_info *function,
    const struct pseudo *target)
{
	struct basic_block *block;
	struct instruction *instruction;
	struct symbol *type = function_type(function);

	if (type == NULL || !is_ptr_type(type->ctype.base_type))
		return (false);

	FOR_EACH_PTR(function->ep->bbs, block) {
		FOR_EACH_PTR(block->insns, instruction) {
			if (instruction->bb != NULL &&
			    instruction->opcode == OP_RET &&
			    strip_function_pointer_casts(instruction->src) ==
			    target)
				return (true);
		} END_FOR_EACH_PTR(instruction);
	} END_FOR_EACH_PTR(block);
	return (false);
}

/*
 * Preserve the selected input of pointer PHIs while traversing one CFG edge.
 * This avoids retaining a predecessor pointer in every analysis point.
 */
static const struct semantic_state *
apply_phi_aliases(struct analysis *analysis, struct function_context *context,
    struct basic_block *parent, const struct semantic_state *input,
    struct basic_block *child)
{
	const struct semantic_state *state = input;
	struct instruction *instruction;

	FOR_EACH_PTR(child->insns, instruction) {
		struct lock_identity_key key;
		struct lock_identity *target;
		struct semantic_state *next;
		struct pseudo *source;
		bool composed;
		bool existed;
		int error;

		if (instruction->opcode != OP_PHI ||
		    !phi_feeds_return(context->function,
		    instruction->target))
			continue;
		source = strip_function_pointer_casts(
		    phi_edge_source(instruction, parent));
		if (source == NULL || source->type == PSEUDO_VOID ||
		    source->type == PSEUDO_UNDEF)
			continue;
		key = (struct lock_identity_key) {
			.analysis_object = source,
			.target_offset = 0
		};
		(void) returned_formal_offset(source, &key);
		error = context_identity_intern(analysis, context,
		    state, key, LOCK_ANALYSIS_OBJECT_PSEUDO, &target, &existed,
		    &composed);
		if (error != 0)
			die("cannot identify pointer phi input: %s",
			    strerror(error));
		if (composed)
			analysis->counts.binding_identities_composed++;
		if (existed)
			analysis->counts.lock_identities_reused++;
		else
			analysis->counts.lock_identities_created++;
		statistics.call_exit_semantic_states_find++;
		error = context_state_set_alias(
		    context->function, state, instruction->target,
		    target, &next, &existed);
		if (error != 0)
			die("cannot record pointer phi alias: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);
		state = next;
	} END_FOR_EACH_PTR(instruction);
	return (state);
}

static bool
context_pseudo_constant(const struct function_context *context,
    const struct pseudo *pseudo, long long *value)
{
	const struct function_info *function = context->function;
	size_t index;

	if (pseudo == NULL)
		return (false);
	if (pseudo->type == PSEUDO_VAL) {
		*value = pseudo->value;
		return (true);
	}
	if (pseudo->type == PSEUDO_ARG && pseudo->nr != 0) {
		return (binding_environment_lookup_constant(context->bindings,
		    pseudo->nr - 1, value));
	}
	if (pseudo->type != PSEUDO_REG || pseudo->def == NULL ||
	    pseudo->def->opcode != OP_LOAD)
		return (false);
	for (index = 0; index < function->tracked_access_count; index++) {
		const struct tracked_access *load =
		    &function->tracked_accesses[index];

		if (load->instruction == pseudo->def &&
		    !is_ptr_type(load->member->representative->ctype.base_type))
			return (binding_environment_lookup_member(
			    context->bindings, load->argument,
			    load->key.target_offset, value));
	}
	return (false);
}

/*
 * Match a full member load ANDed with a constant.  Compose the caller's
 * binding before looking up the field within its enclosing object.
 */
static bool
known_flags_truth(const struct function_context *context,
    const struct semantic_state *state, const struct instruction *test,
    bool *truth)
{
	struct pseudo *load = test->src1;
	struct pseudo *bits = test->src2;
	struct locklint_access access;
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	const struct type_member *member;
	struct symbol *type;
	bool composed;

	if (load->type == PSEUDO_VAL) {
		load = test->src2;
		bits = test->src1;
	}
	/* Integer promotion preserves all bits covered by the hint. */
	if (load->type == PSEUDO_REG && load->def != NULL &&
	    (load->def->opcode == OP_ZEXT || load->def->opcode == OP_SEXT))
		load = load->def->src;
	if (bits->type != PSEUDO_VAL || load->type != PSEUDO_REG ||
	    load->def == NULL || load->def->opcode != OP_LOAD ||
	    !locklint_get_instruction_access(context->function->tu,
	    load->def, &access))
		return (false);
	member = type_member_lookup_exact(access.member);
	if (member == NULL)
		return (false);
	type = type_node_strip(member->representative->ctype.base_type);
	if (load->def->size != type->bit_size ||
	    context_access_key(context, state, &access, &key, &object_type,
	    &composed) != 0 ||
	    object_type != LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY)
		return (false);
	return (locklint_known_flags(&key, member, bits->value, truth));
}

/*
 * A branch may test a single flag or compare a masked field.  Resolve
 * just one constant mask on an otherwise known operand.
 */
static bool
branch_constant(const struct function_context *context,
    const struct pseudo *pseudo, long long *value)
{
	const struct pseudo *operand, *mask;

	if (context_pseudo_constant(context, pseudo, value))
		return (true);
	if (pseudo == NULL || pseudo->type != PSEUDO_REG ||
	    pseudo->def == NULL || pseudo->def->opcode != OP_AND)
		return (false);
	operand = pseudo->def->src1;
	mask = pseudo->def->src2;
	if (operand->type == PSEUDO_VAL) {
		mask = pseudo->def->src1;
		operand = pseudo->def->src2;
	}
	if (mask->type != PSEUDO_VAL ||
	    !context_pseudo_constant(context, operand, value))
		return (false);
	*value &= mask->value;
	return (true);
}

/*
 * Resolve direct Boolean constants, bound discriminants and tracked members,
 * including equality comparisons.  Unknown operands retain both successors.
 */
static bool
state_pseudo_truth(const struct function_context *context,
    const struct semantic_state *state, struct pseudo *pseudo, bool *truth)
{
	const struct lock_identity *alias;
	const struct object_identity *target;
	struct instruction *definition;
	long long left;
	long long right;
	size_t index;

	pseudo = strip_function_pointer_casts(pseudo);
	if (pseudo == NULL)
		return (false);
	if (branch_constant(context, pseudo, &left)) {
		*truth = left != 0;
		return (true);
	}
	if (context->function->tracked_access_count != 0 &&
	    tracked_pointer_target(context, pseudo, &target)) {
		*truth = target != NULL;
		return (true);
	}
	alias = context_state_alias(state, pseudo);
	if (alias != NULL &&
	    alias->analysis_object_type == LOCK_ANALYSIS_OBJECT_PSEUDO) {
		const struct pseudo *value = alias->key.analysis_object;

		if (value->type == PSEUDO_VAL) {
			*truth = value->value != 0;
			return (true);
		}
	}
	definition = pseudo->type == PSEUDO_REG ? pseudo->def : NULL;
	if (definition != NULL && definition->opcode == OP_AND &&
	    locklint_has_known_flags() &&
	    known_flags_truth(context, state, definition, truth))
		return (true);
	if (definition != NULL &&
	    (definition->opcode == OP_SET_EQ ||
	    definition->opcode == OP_SET_NE) &&
	    branch_constant(context, definition->src1, &left) &&
	    branch_constant(context, definition->src2, &right)) {
		*truth = definition->opcode == OP_SET_EQ ?
		    left == right : left != right;
		return (true);
	}
	for (index = 0; index < state->locks->count; index++) {
		const struct lock_identity *lock =
		    state->locks->entries[index].lock;

		if (lock->analysis_object_type == LOCK_ANALYSIS_OBJECT_PSEUDO &&
		    lock->key.analysis_object == pseudo) {
			*truth = true;
			return (true);
		}
	}
	return (false);
}

static void
add_derived_protector(struct function_info *function,
    struct lock_identity_key key)
{
	struct lock_identity_key *entries;
	size_t index;
	size_t capacity;

	for (index = 0; index < function->derived_protector_count; index++) {
		struct lock_identity_key *candidate =
		    &function->derived_protectors[index];

		if (candidate->target_offset == key.target_offset &&
		    same_pseudo_expression(NULL,
		    (struct pseudo *)candidate->analysis_object,
		    (struct pseudo *)key.analysis_object, 0))
			return;
	}
	if (function->derived_protector_count ==
	    function->derived_protector_capacity) {
		capacity = function->derived_protector_capacity == 0 ?
		    4 : function->derived_protector_capacity * 2;
		if (capacity < function->derived_protector_capacity ||
		    capacity > SIZE_MAX / sizeof (*entries))
			die("too many derived protector identities");
		entries = realloc(function->derived_protectors,
		    capacity * sizeof (*entries));
		if (entries == NULL)
			die("cannot allocate derived protector identities");
		function->derived_protectors = entries;
		function->derived_protector_capacity = capacity;
	}
	function->derived_protectors[
	    function->derived_protector_count++] = key;
}

static void
collect_derived_lock_access(struct function_info *function,
    const struct locklint_access *access, bool require_formal)
{
	enum lock_analysis_object_type object_type;
	struct lock_identity_key key;

	if (access->root == NULL ||
	    lock_identity_key_from_access(access, &key, &object_type) != 0 ||
	    object_type != LOCK_ANALYSIS_OBJECT_PSEUDO ||
	    (require_formal &&
	    !pseudo_uses_formal((struct pseudo *)key.analysis_object, 0)))
		return;
	add_derived_protector(function, key);
}

static void
collect_derived_protector_leaf(const struct locklint_access *access,
    void *data_arg)
{
	struct function_info *function = data_arg;
	struct locklint_data_policy policy;
	struct locklint_access protector;

	if (!locklint_data_policy(access, &policy, &protector) ||
	    (policy.protection != LOCKLINT_PROTECTION_MUTEX &&
	    policy.protection != LOCKLINT_PROTECTION_RWLOCK))
		return;
	collect_derived_lock_access(function, &protector, true);
}

/*
 * Each slot can become demanded and then ambiguous at most once.
 * Propagate both changes, including through recursive forwarding.
 */
static bool
add_member_demand(struct function_info *function, struct member_demand demand)
{
	struct member_demand *entries = function->member_demands;
	size_t count = function->member_demand_count;
	size_t index;

	for (index = 0; index < count; index++) {
		struct member_demand *prior = &entries[index];

		if (prior->argument != demand.argument ||
		    prior->target_offset != demand.target_offset)
			continue;
		if (prior->member == NULL || prior->member == demand.member)
			return (false);
		prior->member = NULL;
		return (true);
	}
	if (count >= SIZE_MAX / sizeof (*entries))
		die("too many member demands");
	entries = realloc(entries, (count + 1) * sizeof (*entries));
	if (entries == NULL)
		die("cannot allocate member demands");
	entries[count] = demand;
	function->member_demands = entries;
	function->member_demand_count++;
	return (true);
}

/*
 * Only integer loads demand a scalar binding.  A pointer load used as
 * a call argument can use the caller's object binding directly.  Stores
 * retain their original coordinates until the caller is known.
 */
static void
collect_tracked_access(struct function_info *function,
    const struct instruction *insn)
{
	struct locklint_access access;
	struct tracked_access entry = { .instruction = insn };
	struct tracked_access *entries;
	struct symbol *type;
	size_t count = function->tracked_access_count;

	if (!locklint_get_instruction_access(function->tu, insn, &access))
		return;
	entry.member = type_member_lookup_exact(access.member);
	if (!locklint_tracks_member(entry.member))
		return;
	type = type_node_strip(entry.member->representative->ctype.base_type);
	if (type->type == SYM_ARRAY)
		type = type->ctype.base_type;
	if (insn->size != type->bit_size ||
	    lock_identity_key_from_access(&access, &entry.key,
	    &entry.object_type) != 0)
		return;
	if (insn->opcode == OP_LOAD &&
	    !is_ptr_type(entry.member->representative->ctype.base_type)) {
		if (!identity_formal_argument(function, entry.key,
		    entry.object_type, &entry.argument))
			return;
		(void) add_member_demand(function, (struct member_demand) {
			.member = entry.member,
			.target_offset = entry.key.target_offset,
			.argument = entry.argument
		});
	}
	if (count >= SIZE_MAX / sizeof (*entries))
		die("too many tracked member accesses");
	entries = realloc(function->tracked_accesses,
	    (count + 1) * sizeof (*entries));
	if (entries == NULL)
		die("cannot allocate tracked member accesses");
	entries[count] = entry;
	function->tracked_accesses = entries;
	function->tracked_access_count++;
}

/*
 * Retain derived lock expressions, selected accesses, stored-target load
 * demands and exact bare formal forwarding relations in one instruction
 * traversal.  Forwarding relations are temporary: only their transitive
 * demands remain after collection.
 */
static void
collect_function_demands(void)
{
	struct stored_target_forwarding_collection forwardings = { 0 };
	bool track_values = locklint_tracks_values();
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct basic_block *block;

		FOR_EACH_PTR(function->ep->bbs, block) {
			struct operation_profile_builder profile_builder = { 0 };
			struct instruction *instruction;

			FOR_EACH_PTR(block->insns, instruction) {
				struct locklint_access access = { 0 };
				enum locklint_lock_mode mode;

				if (instruction->bb == NULL)
					continue;
				collect_stored_target_demand(function, instruction);
				collect_stored_target_forwarding(&forwardings,
				    function, instruction);
				collect_operation_profile_instruction(function,
				    &profile_builder, instruction);
				if (instruction->opcode == OP_LOAD ||
				    instruction->opcode == OP_STORE) {
					if (track_values)
						collect_tracked_access(function,
						    instruction);
					(void)
					    locklint_for_each_instruction_leaf_access(
					    function->tu, instruction,
					    collect_derived_protector_leaf,
					    function);
				}
				if (locklint_get_lock_action(function->tu,
				    instruction, &access, &mode) !=
				    LOCKLINT_LOCK_NONE)
					collect_derived_lock_access(function,
					    &access, false);
			} END_FOR_EACH_PTR(instruction);
			while (profile_builder.stores_head != NULL) {
				struct operation_profile_store *store =
				    profile_builder.stores_head;

				profile_builder.stores_head = store->next;
				free(store);
			}
		} END_FOR_EACH_PTR(block);
	}
	callgraph_iter_close(iterator);

	propagate_stored_target_demands(&forwardings);
	free(forwardings.entries);

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		if (function->stored_target_demand_count > 1) {
			qsort(function->stored_target_demands,
			    function->stored_target_demand_count,
			    sizeof (*function->stored_target_demands),
			    compare_stored_target_demand_qsort);
		}
	}
	callgraph_iter_close(iterator);
}

static int
compare_stored_target_demand_qsort(const void *left_arg,
    const void *right_arg)
{
	const struct stored_target_demand *left = left_arg;
	const struct stored_target_demand *right = right_arg;

	if (left->argument != right->argument)
		return (left->argument < right->argument ? -1 : 1);
	if (left->target_offset != right->target_offset)
		return (left->target_offset < right->target_offset ? -1 : 1);
	if (left->target_length != right->target_length)
		return (left->target_length < right->target_length ? -1 : 1);
	return (0);
}

static int
compare_operation_family_entry(const void *left_arg,
    const void *right_arg)
{
	const struct operation_family_entry *left = left_arg;
	const struct operation_family_entry *right = right_arg;

	if (left->target_offset != right->target_offset)
		return (left->target_offset < right->target_offset ? -1 : 1);
	if (left->target_length != right->target_length)
		return (left->target_length < right->target_length ? -1 : 1);
	return (0);
}

/*
 * Order immutable profiles by complete entry content so the function-owned
 * AVL can both retain stable profile objects and suppress duplicates.
 */
static int
compare_operation_family_profile(const void *left_arg, const void *right_arg)
{
	const struct operation_family_profile *left = left_arg;
	const struct operation_family_profile *right = right_arg;
	avl_tree_t *left_entries = (avl_tree_t *)&left->entries;
	avl_tree_t *right_entries = (avl_tree_t *)&right->entries;
	struct operation_family_entry *left_entry;
	struct operation_family_entry *right_entry;
	int result;

	result = AVL_PCMP(left->type, right->type);
	if (result != 0)
		return (result);
	if (left->count != right->count)
		return (left->count < right->count ? -1 : 1);
	/*
	 * The AVL traversal interface is not const-qualified, but does not
	 * modify the immutable profile or its entries.
	 */
	left_entry = avl_first(left_entries);
	right_entry = avl_first(right_entries);
	while (left_entry != NULL) {
		result = compare_operation_family_entry(left_entry, right_entry);
		if (result != 0)
			return (result);
		result = AVL_PCMP(left_entry->targets, right_entry->targets);
		if (result != 0)
			return (result);
		left_entry = AVL_NEXT(left_entries, left_entry);
		right_entry = AVL_NEXT(right_entries, right_entry);
	}
	return (0);
}

static int
compare_operation_family_index_entry(const void *left_arg,
    const void *right_arg)
{
	const struct operation_family_index_entry *left = left_arg;
	const struct operation_family_index_entry *right = right_arg;
	int result;

	result = AVL_PCMP(left->type, right->type);
	if (result != 0)
		return (result);
	if (left->target_offset != right->target_offset)
		return (left->target_offset < right->target_offset ? -1 : 1);
	if (left->target_length != right->target_length)
		return (left->target_length < right->target_length ? -1 : 1);
	return (0);
}

static int
compare_operation_family_index_candidate(const void *left_arg,
    const void *right_arg)
{
	const struct operation_family_index_candidate *left = left_arg;
	const struct operation_family_index_candidate *right = right_arg;

	return (AVL_PCMP(left->profile, right->profile));
}

/*
 * Retain one exact formal-relative callback demand, suppressing duplicates
 * from direct loads and transitive forwarding.
 */
static bool
add_stored_target_demand(struct function_info *function,
    struct stored_target_demand demand)
{
	struct stored_target_demand *entries;
	size_t capacity;
	size_t index;

	for (index = 0; index < function->stored_target_demand_count; index++) {
		if (compare_stored_target_demand_qsort(
		    &function->stored_target_demands[index], &demand) == 0)
			return (false);
	}
	if (function->stored_target_demand_count ==
	    function->stored_target_demand_capacity) {
		capacity = function->stored_target_demand_capacity == 0 ?
		    4 : function->stored_target_demand_capacity * 2;
		if (capacity < function->stored_target_demand_capacity ||
		    capacity > SIZE_MAX / sizeof (*entries))
			die("too many stored target demands");
		entries = realloc(function->stored_target_demands,
		    capacity * sizeof (*entries));
		if (entries == NULL)
			die("cannot allocate stored target demands");
		function->stored_target_demands = entries;
		function->stored_target_demand_capacity = capacity;
	}
	function->stored_target_demands[
	    function->stored_target_demand_count++] = demand;
	return (true);
}

/*
 * Collect exact function-pointer loads rooted in pointer formals.  Projection
 * can then answer only the callee's observed regions instead of importing an
 * entire caller target map or guessing at pointee bounds.
 */
static void
collect_stored_target_demand(struct function_info *function,
    struct instruction *instruction)
{
	struct stored_target_demand demand;
	struct locklint_access access;
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	uint64_t length;

	if (instruction->opcode != OP_LOAD ||
	    !function_pointer_type(instruction->type) ||
	    !locklint_get_instruction_access(function->tu, instruction,
	    &access) ||
	    !locklint_access_size(&access, &length) ||
	    function_access_coordinates(function, &access, &key,
	    &object_type) != 0 ||
	    !identity_formal_argument(function, key, object_type,
	    &demand.argument))
		return;
	demand.target_offset = key.target_offset;
	demand.target_length = length;
	(void) add_stored_target_demand(function, demand);
}

static bool
operation_family_region_valid(int64_t offset, uint64_t length)
{
	return (length != 0 && length <= INT64_MAX &&
	    offset <= INT64_MAX - (int64_t)length + 1);
}

static bool
operation_family_regions_overlap(int64_t left_offset, uint64_t left_length,
    int64_t right_offset, uint64_t right_length)
{
	int64_t left_end;
	int64_t right_end;

	if (!operation_family_region_valid(left_offset, left_length) ||
	    !operation_family_region_valid(right_offset, right_length))
		return (false);
	left_end = left_offset + (int64_t)left_length - 1;
	right_end = right_offset + (int64_t)right_length - 1;
	return (left_offset <= right_end && right_offset <= left_end);
}

static void
operation_profile_store_add(struct operation_profile_builder *builder,
    struct operation_profile_store store)
{
	struct operation_profile_store *entry;

	entry = malloc(sizeof (*entry));
	if (entry == NULL)
		die("cannot allocate operation profile store");
	*entry = store;
	entry->next = NULL;
	if (builder->stores_tail != NULL)
		builder->stores_tail->next = entry;
	else
		builder->stores_head = entry;
	builder->stores_tail = entry;
}

/*
 * Apply one source-ordered store to an entry AVL whose ranges do not overlap.
 * A zero-length lookup key sorts immediately before any entry at the store's
 * offset, so only the preceding range and following affected range need
 * inspection.
 */
static void
operation_family_entry_apply(struct operation_family_profile *profile,
    const struct operation_profile_store *store)
{
	struct operation_family_entry lookup = {
		.target_offset = store->target_offset
	};
	struct operation_family_entry *entry;
	avl_index_t where;
	int64_t store_end;

	entry = avl_find(&profile->entries, &lookup, &where);
	if (entry != NULL)
		abort();
	entry = avl_nearest(&profile->entries, where, AVL_BEFORE);
	if (entry == NULL ||
	    !operation_family_regions_overlap(entry->target_offset,
	    entry->target_length, store->target_offset, store->target_length))
		entry = avl_nearest(&profile->entries, where, AVL_AFTER);
	store_end = store->target_offset + (int64_t)store->target_length - 1;
	while (entry != NULL && entry->target_offset <= store_end) {
		struct operation_family_entry *next =
		    AVL_NEXT(&profile->entries, entry);

		if (operation_family_regions_overlap(entry->target_offset,
		    entry->target_length, store->target_offset,
		    store->target_length)) {
			avl_remove(&profile->entries, entry);
			free(entry);
			profile->count--;
		}
		entry = next;
	}
	if (store->targets == NULL)
		return;
	entry = malloc(sizeof (*entry));
	if (entry == NULL)
		die("cannot allocate operation family entry");
	*entry = (struct operation_family_entry) {
		.target_offset = store->target_offset,
		.target_length = store->target_length,
		.targets = store->targets,
		.assignment = store->assignment
	};
	if (avl_find(&profile->entries, entry, &where) != NULL)
		abort();
	avl_insert(&profile->entries, entry, where);
	profile->count++;
}

static void
operation_family_profile_free(struct operation_family_profile *profile)
{
	struct operation_family_entry *entry;

	while ((entry = avl_first(&profile->entries)) != NULL) {
		avl_remove(&profile->entries, entry);
		free(entry);
	}
	avl_destroy(&profile->entries);
	free(profile);
}

/*
 * Retain one straight-line returned operation family.  Only stores after the
 * final call in the return block participate, so an unanalyzed call cannot
 * silently mutate an object after assignments have been summarized.
 */
static void
operation_family_profile_finish(struct function_info *function,
    const struct operation_profile_builder *builder, struct pseudo *returned)
{
	struct operation_family_profile *profile;
	struct operation_family_profile *existing;
	const struct operation_profile_store *store;
	avl_index_t where;
	struct symbol *return_type;

	returned = strip_function_pointer_casts(returned);
	if (returned == NULL || returned->type != PSEUDO_REG)
		return;
	return_type = function_type(function);
	if (return_type == NULL ||
	    (return_type = type_node_strip(return_type->ctype.base_type)) ==
	    NULL || return_type->type != SYM_PTR ||
	    (return_type =
	    type_compound_resolve(return_type->ctype.base_type)) == NULL)
		return;
	profile = calloc(1, sizeof (*profile));
	if (profile == NULL)
		die("cannot allocate operation family profile");
	if ((profile->type = type_lookup_exact(return_type)) == NULL) {
		free(profile);
		return;
	}
	avl_create(&profile->entries, compare_operation_family_entry,
	    sizeof (struct operation_family_entry),
	    offsetof(struct operation_family_entry, by_region));
	for (store = builder->stores_head; store != NULL; store = store->next) {
		if (store->analysis_object == returned &&
		    store->call_generation == builder->call_generation)
			operation_family_entry_apply(profile, store);
	}
	if (profile->count < 2) {
		operation_family_profile_free(profile);
		return;
	}
	if (function->operation_family_profile_count == 0) {
		avl_create(&function->operation_family_profiles,
		    compare_operation_family_profile,
		    sizeof (struct operation_family_profile),
		    offsetof(struct operation_family_profile, by_content));
	}
	existing = avl_find(&function->operation_family_profiles, profile,
	    &where);
	if (existing != NULL) {
		operation_family_profile_free(profile);
		return;
	}
	avl_insert(&function->operation_family_profiles, profile, where);
	function->operation_family_profile_count++;
}

/*
 * Return the index entry for one exact canonical type and member range.
 * Callers traverse the entry's candidate AVL in stable profile order.
 */
static struct operation_family_index_entry *
operation_family_index_lookup(struct operation_family_index *index,
    const struct ll_type *type, int64_t target_offset, uint64_t target_length)
{
	struct operation_family_index_entry lookup = {
		.type = type,
		.target_offset = target_offset,
		.target_length = target_length
	};

	return (avl_find(&index->entries, &lookup, NULL));
}

static void
operation_family_index_add(struct operation_family_index *index,
    const struct operation_family_profile *profile,
    const struct operation_family_entry *member)
{
	struct operation_family_index_entry lookup = {
		.type = profile->type,
		.target_offset = member->target_offset,
		.target_length = member->target_length
	};
	struct operation_family_index_entry *entry;
	struct operation_family_index_candidate lookup_candidate = {
		.profile = profile
	};
	struct operation_family_index_candidate *candidate;
	avl_index_t where;
	avl_index_t candidate_where;

	entry = avl_find(&index->entries, &lookup, &where);
	if (entry == NULL) {
		entry = calloc(1, sizeof (*entry));
		if (entry == NULL)
			die("cannot allocate operation family index entry");
		entry->type = profile->type;
		entry->target_offset = member->target_offset;
		entry->target_length = member->target_length;
		avl_create(&entry->candidates,
		    compare_operation_family_index_candidate,
		    sizeof (struct operation_family_index_candidate),
		    offsetof(struct operation_family_index_candidate,
		    by_profile));
		avl_insert(&index->entries, entry, where);
	}
	candidate = avl_find(&entry->candidates, &lookup_candidate,
	    &candidate_where);
	if (candidate != NULL) {
		if (candidate->targets != member->targets)
			abort();
		return;
	}
	candidate = malloc(sizeof (*candidate));
	if (candidate == NULL)
		die("cannot allocate operation family index candidate");
	*candidate = (struct operation_family_index_candidate) {
		.profile = profile,
		.targets = member->targets
	};
	avl_insert(&entry->candidates, candidate, candidate_where);
	entry->candidate_count++;
	index->candidate_count++;
}

/*
 * Build one AVL key per canonical type and exact member range after profile
 * collection.  Each key owns an AVL of stable profile candidates, avoiding
 * repeated type/range storage and unbounded reallocating arrays.
 */
static void
operation_family_index_build(struct operation_family_index *index)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	avl_create(&index->entries, compare_operation_family_index_entry,
	    sizeof (struct operation_family_index_entry),
	    offsetof(struct operation_family_index_entry, by_key));
	index->initialized = true;
	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct operation_family_profile *profile;

		if (function->operation_family_profile_count == 0)
			continue;
		for (profile = avl_first(&function->operation_family_profiles);
		    profile != NULL;
		    profile = AVL_NEXT(&function->operation_family_profiles,
		    profile)) {
			struct operation_family_entry *member;

			for (member = avl_first(&profile->entries);
			    member != NULL;
			    member = AVL_NEXT(&profile->entries, member))
				operation_family_index_add(index, profile, member);
		}
	}
	callgraph_iter_close(iterator);
	{
		struct operation_family_index_entry *entry;

		for (entry = avl_first(&index->entries); entry != NULL;
		    entry = AVL_NEXT(&index->entries, entry)) {
			if (operation_family_index_lookup(index, entry->type,
			    entry->target_offset, entry->target_length) != entry ||
			    avl_numnodes(&entry->candidates) !=
			    entry->candidate_count)
				abort();
		}
		if (operation_family_index_lookup(index, NULL, 0, 0) != NULL)
			abort();
	}
}

static void
operation_family_index_free(struct operation_family_index *index)
{
	struct operation_family_index_entry *entry;
	void *cookie = NULL;

	if (!index->initialized)
		return;
	while ((entry = avl_destroy_nodes(&index->entries, &cookie)) != NULL) {
		struct operation_family_index_candidate *candidate;
		void *candidate_cookie = NULL;

		while ((candidate = avl_destroy_nodes(&entry->candidates,
		    &candidate_cookie)) != NULL)
			free(candidate);
		avl_destroy(&entry->candidates);
		free(entry);
	}
	avl_destroy(&index->entries);
	*index = (struct operation_family_index){ 0 };
}

static void
collect_operation_profile_instruction(struct function_info *function,
    struct operation_profile_builder *builder,
    struct instruction *instruction)
{
	if (instruction->opcode == OP_CALL) {
		builder->call_generation++;
		return;
	}
	if (instruction->opcode == OP_RET) {
		operation_family_profile_finish(function, builder,
		    instruction->src);
		return;
	}
	if (instruction->opcode == OP_STORE) {
		struct locklint_access access;
		struct lock_identity_key key;
		enum lock_analysis_object_type object_type;
		const struct call_target_set *targets = NULL;
		struct pseudo *value =
		    strip_function_pointer_casts(instruction->target);
		uint64_t length;

		if (!locklint_get_instruction_access(function->tu, instruction,
		    &access) ||
		    !locklint_access_size(&access, &length) ||
		    function_access_coordinates(function, &access, &key,
		    &object_type) != 0 ||
		    object_type != LOCK_ANALYSIS_OBJECT_PSEUDO ||
		    !operation_family_region_valid(key.target_offset, length))
			return;
		if (value != NULL && value->type == PSEUDO_SYM)
			targets = callgraph_symbol_targets(function, value->sym);
		operation_profile_store_add(builder,
		    (struct operation_profile_store) {
			.analysis_object = key.analysis_object,
			.target_offset = key.target_offset,
			.target_length = length,
			.targets = targets,
			.assignment = instruction,
			.call_generation = builder->call_generation
		    });
	}
}

/*
 * Retain only direct calls which pass a bare caller pointer formal to a
 * callee pointer formal.  Excluding offsets keeps recursive forwarding finite
 * and leaves derived pointer expressions for a separate design.
 */
static void
collect_stored_target_forwarding(
    struct stored_target_forwarding_collection *collection,
    struct function_info *caller, struct instruction *instruction)
{
	struct function_info *callee;
	struct pseudo *function;
	unsigned int callee_argument = 0;

	if (instruction->opcode != OP_CALL ||
	    (function = strip_function_pointer_casts(instruction->func)) ==
	    NULL || function->type != PSEUDO_SYM ||
	    (callee = callgraph_callee(caller, instruction)) == NULL)
		return;
	for (;;) {
		struct stored_target_forwarding *entries;
		struct locklint_access access;
		struct lock_identity_key key;
		enum lock_analysis_object_type object_type;
		struct symbol *formal =
		    function_formal_argument(callee, callee_argument);
		unsigned int caller_argument;
		size_t capacity;

		if (formal == NULL)
			break;
		if (!formal_is_pointer(formal) ||
		    !locklint_get_call_argument_access(caller->tu, instruction,
		    callee_argument, &access) ||
		    function_access_coordinates(caller, &access, &key,
		    &object_type) != 0 ||
		    key.target_offset != 0 ||
		    !identity_formal_argument(caller, key, object_type,
		    &caller_argument)) {
			callee_argument++;
			continue;
		}
		if (collection->count == collection->capacity) {
			capacity = collection->capacity == 0 ?
			    16 : collection->capacity * 2;
			if (capacity < collection->capacity ||
			    capacity > SIZE_MAX / sizeof (*entries))
				die("too many stored target forwardings");
			entries = realloc(collection->entries,
			    capacity * sizeof (*entries));
			if (entries == NULL)
				die("cannot allocate stored target forwardings");
			collection->entries = entries;
			collection->capacity = capacity;
		}
		collection->entries[collection->count++] =
		    (struct stored_target_forwarding) {
			.caller = caller,
			.callee = callee,
			.caller_argument = caller_argument,
			.callee_argument = callee_argument
		};
		callee_argument++;
	}
}

/*
 * Compute the finite closure of exact bare-formal forwarding.  Demand arrays
 * are small and deduplicated on insertion; the temporary flat relation keeps
 * collection linear and avoids repeated whole-program instruction scans.
 */
static void
propagate_stored_target_demands(
    const struct stored_target_forwarding_collection *collection)
{
	bool changed;

	do {
		size_t forwarding_index;

		changed = false;
		for (forwarding_index = 0;
		    forwarding_index < collection->count;
		    forwarding_index++) {
			const struct stored_target_forwarding *forwarding =
			    &collection->entries[forwarding_index];
			size_t demand_index;

			for (demand_index = 0;
			    demand_index <
			    forwarding->callee->stored_target_demand_count;
			    demand_index++) {
				struct stored_target_demand demand =
				    forwarding->callee->
				    stored_target_demands[demand_index];

				if (demand.argument !=
				    forwarding->callee_argument)
					continue;
				demand.argument = forwarding->caller_argument;
				if (add_stored_target_demand(
				    forwarding->caller, demand))
					changed = true;
			}
			for (demand_index = 0;
			    demand_index <
			    forwarding->callee->member_demand_count;
			    demand_index++) {
				struct member_demand demand =
				    forwarding->callee->
				    member_demands[demand_index];

				if (demand.argument !=
				    forwarding->callee_argument)
					continue;
				demand.argument = forwarding->caller_argument;
				if (add_member_demand(forwarding->caller,
				    demand))
					changed = true;
			}
		}
	} while (changed);
}

/*
 * Compare one caller expression with a callee expression after substituting
 * the call's actual pseudos for formal arguments.  After substitution, clear
 * the call so a caller formal is compared rather than substituted again.
 */
static bool
same_pseudo_expression(const struct instruction *insn,
    struct pseudo *source, struct pseudo *candidate, unsigned int depth)
{
	struct instruction *source_def;
	struct instruction *candidate_def;

	if (source == NULL || candidate == NULL || depth > 32)
		return (false);
	if (source == candidate)
		return (true);
	if (source->type == PSEUDO_ARG && insn != NULL) {
		if (source->nr == 0)
			return (false);
		return (same_pseudo_expression(
		    NULL, call_argument_pseudo(insn, source->nr - 1), candidate,
		    depth + 1));
	}
	if (source->type != candidate->type)
		return (false);
	switch (source->type) {
	case PSEUDO_ARG:
		return (source->nr == candidate->nr);
	case PSEUDO_SYM:
		return (source->sym == candidate->sym);
	case PSEUDO_VAL:
		return (source->value == candidate->value);
	case PSEUDO_REG:
		break;
	default:
		return (false);
	}
	source_def = source->def;
	candidate_def = candidate->def;
	if (source_def == NULL || candidate_def == NULL)
		return (false);
	if (source_def->opcode == OP_PTRCAST)
		return (same_pseudo_expression(insn, source_def->src, candidate,
		    depth + 1));
	if (candidate_def->opcode == OP_PTRCAST)
		return (same_pseudo_expression(insn, source,
		    candidate_def->src, depth + 1));
	if (source_def->opcode != candidate_def->opcode ||
	    source_def->size != candidate_def->size)
		return (false);
	switch (source_def->opcode) {
	case OP_PTRCAST:
	case OP_ZEXT:
	case OP_SEXT:
		return (same_pseudo_expression(insn, source_def->src,
		    candidate_def->src, depth + 1));
	case OP_LOAD:
		return (source_def->offset == candidate_def->offset &&
		    same_pseudo_expression(insn, source_def->src,
		    candidate_def->src, depth + 1));
	case OP_ADD:
	case OP_MUL:
		return ((same_pseudo_expression(insn, source_def->src1,
		    candidate_def->src1, depth + 1) &&
		    same_pseudo_expression(insn, source_def->src2,
		    candidate_def->src2, depth + 1)) ||
		    (same_pseudo_expression(insn, source_def->src1,
		    candidate_def->src2, depth + 1) &&
		    same_pseudo_expression(insn, source_def->src2,
		    candidate_def->src1, depth + 1)));
	case OP_SUB:
		return (same_pseudo_expression(insn, source_def->src1,
		    candidate_def->src1, depth + 1) &&
		    same_pseudo_expression(insn, source_def->src2,
		    candidate_def->src2, depth + 1));
	default:
		return (false);
	}
}

static size_t
call_derived_bindings(const struct function_info *callee,
    const struct semantic_state *caller_state, const struct instruction *insn,
    struct derived_binding *bindings)
{
	size_t binding_count = 0;
	size_t source_index;

	for (source_index = 0;
	    source_index < callee->derived_protector_count; source_index++) {
		struct lock_identity_key source =
		    callee->derived_protectors[source_index];
		size_t lock_index;

		if (!pseudo_uses_formal(
		    (struct pseudo *)source.analysis_object, 0))
			continue;
		for (lock_index = 0;
		    lock_index < caller_state->locks->count; lock_index++) {
			const struct lock_identity *lock =
			    caller_state->locks->entries[lock_index].lock;

			if (lock->analysis_object_type !=
			    LOCK_ANALYSIS_OBJECT_PSEUDO ||
			    source.target_offset != lock->key.target_offset ||
			    !same_pseudo_expression(insn,
			    (struct pseudo *)source.analysis_object,
			    (struct pseudo *)lock->key.analysis_object, 0))
				continue;
			bindings[binding_count++] = (struct derived_binding) {
				.source = source,
				.actual_identity = lock
			};
			break;
		}
	}
	return (binding_count);
}

/*
 * Resolve a selected pointer load for a call or branch.  An explicit
 * null is a known value.  A local store makes the initializer insufficient.
 */
static bool
tracked_pointer_target(const struct function_context *caller,
    const struct pseudo *arg, const struct object_identity **target)
{
	const struct function_info *function = caller->function;
	const struct tracked_access *load = NULL;
	struct lock_identity_key slot;
	enum lock_analysis_object_type type;
	size_t index;

	if (arg == NULL || arg->type != PSEUDO_REG || arg->def == NULL ||
	    arg->def->opcode != OP_LOAD)
		return (false);
	for (index = 0; index < function->tracked_access_count; index++) {
		if (function->tracked_accesses[index].instruction == arg->def) {
			load = &function->tracked_accesses[index];
			break;
		}
	}
	if (load == NULL ||
	    !is_ptr_type(load->member->representative->ctype.base_type))
		return (false);
	slot = load->key;
	type = load->object_type;
	(void) compose_caller_identity(caller, &slot, &type);
	if (type != LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY)
		return (false);
	for (index = 0; index < function->tracked_access_count; index++) {
		const struct tracked_access *access =
		    &function->tracked_accesses[index];
		struct lock_identity_key key = access->key;

		if (access->instruction->opcode != OP_STORE)
			continue;
		type = access->object_type;
		(void) compose_caller_identity(caller, &key, &type);
		if (key.analysis_object == slot.analysis_object &&
		    key.target_offset == slot.target_offset)
			return (false);
	}
	return (track_value_lookup_object(slot.analysis_object,
	    slot.target_offset, load->member, target));
}

static const struct lock_identity *
call_argument_identity(struct analysis *analysis,
    const struct function_context *caller,
    const struct semantic_state *caller_state,
    const struct instruction *insn, unsigned int index)
{
	struct locklint_access access = { 0 };
	const struct object_identity *target = NULL;
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	struct lock_identity *identity;
	struct pseudo *pseudo;
	bool composed;
	bool existed;
	int error;

	if (caller->function->tracked_access_count != 0) {
		pseudo = call_argument_pseudo(insn, index);
		(void) tracked_pointer_target(caller,
		    strip_function_pointer_casts(pseudo), &target);
	}
	if (target != NULL) {
		key.analysis_object = target;
		key.target_offset = 0;
		composed = true;
		error = lock_identity_intern(analysis->lock_identities, key,
		    LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY, &identity, &existed);
	} else if (locklint_get_call_argument_access(caller->function->tu,
	    insn, index, &access)) {
		error = context_access_identity(analysis, caller, caller_state,
		    &access,
		    &identity, &existed, &composed);
	} else {
		pseudo = call_argument_pseudo(insn, index);
		if (pseudo == NULL)
			die("cannot identify call argument %u", index);
		key.analysis_object = pseudo;
		key.target_offset = 0;
		object_type = LOCK_ANALYSIS_OBJECT_PSEUDO;
		error = context_identity_intern(analysis, caller, caller_state, key,
		    object_type, &identity, &existed, &composed);
	}
	if (error != 0)
		die("cannot identify call argument %u: %s", index,
		    strerror(error));
	if (composed)
		analysis->counts.binding_identities_composed++;
	if (existed)
		analysis->counts.lock_identities_reused++;
	else
		analysis->counts.lock_identities_created++;
	return (identity);
}

struct assumed_region_builder {
	struct function_info *function;
	const struct instruction *instruction;
};

static void
record_assumed_target(const struct locklint_access *access,
    const struct expression *expr, void *data_arg)
{
	struct assumed_region_builder *data = data_arg;
	struct assumed_region *assumed;
	struct locklint_data_policy policy;
	struct locklint_access protector;
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	uint64_t length;

	(void) expr;
	assumed = calloc(1, sizeof (*assumed));
	if (assumed == NULL)
		die("cannot allocate assumed-protection region");
	assumed->marker = data->instruction;
	if (access != NULL && locklint_access_size(access, &length) &&
	    function_access_coordinates(data->function, access, &key,
	    &object_type) == 0) {
		assumed->valid = true;
		assumed->region = (struct visibility_region) {
			.analysis_object = key.analysis_object,
			.target_offset = key.target_offset,
			.target_length = length
		};
		assumed->object_type = object_type;
		assumed->name = locklint_access_name(access);
		if (locklint_data_policy(access, &policy, &protector) &&
		    policy.protection == LOCKLINT_PROTECTION_MUTEX &&
		    function_access_coordinates(data->function, &protector,
		    &assumed->mutex, &assumed->mutex_object_type) == 0) {
			assumed->has_mutex = true;
			assumed->mutex_name =
			    locklint_access_name(&protector);
		}
	}
	*data->function->assumed_regions_tail = assumed;
	data->function->assumed_regions_tail = &assumed->next;
}

static void
collect_assumed_regions(void)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct basic_block *bb;

		FOR_EACH_PTR(function->ep->bbs, bb) {
			struct instruction *instruction;

			FOR_EACH_PTR(bb->insns, instruction) {
				struct assumed_region_builder data = {
					.function = function,
					.instruction = instruction
				};

				(void) locklint_for_each_assumed_target(
				    function->tu, instruction,
				    record_assumed_target, &data);
			} END_FOR_EACH_PTR(instruction);
		} END_FOR_EACH_PTR(bb);
	}
	callgraph_iter_close(iterator);
}

/* Block dominance alone does not order instructions in the same block. */
static bool
store_dominates_call(const struct instruction *store,
    const struct instruction *call)
{
	struct instruction *insn;

	if (store->bb != call->bb)
		return (domtree_dominates(store->bb, call->bb));
	FOR_EACH_PTR(call->bb->insns, insn) {
		if (insn == store || insn == call)
			return (insn == store);
	} END_FOR_EACH_PTR(insn);
	return (false);
}

/*
 * TRACK_VALUE promises invariance after initialization.  A local store
 * must be unique and dominate the call.  A named object or the target of
 * a resolved pointer load can supply its initializer.  A forwarded formal
 * must use its incoming binding so that an unknown value stays unknown.
 */
static bool
tracked_member_value(const struct function_context *caller,
    const struct instruction *call, const struct lock_identity *actual,
    const struct member_demand *demand, long long *value)
{
	const struct function_info *function = caller->function;
	const struct instruction *store = NULL;
	int64_t offset = demand->target_offset;
	size_t index;

	if ((offset > 0 && actual->key.target_offset > INT64_MAX - offset) ||
	    (offset < 0 && actual->key.target_offset < INT64_MIN - offset))
		return (false);
	offset += actual->key.target_offset;
	for (index = 0; index < function->tracked_access_count; index++) {
		const struct tracked_access *access =
		    &function->tracked_accesses[index];
		struct lock_identity_key key = access->key;
		enum lock_analysis_object_type type = access->object_type;

		if (access->instruction->opcode != OP_STORE)
			continue;
		(void) compose_caller_identity(caller, &key, &type);
		if (key.analysis_object != actual->key.analysis_object ||
		    key.target_offset != offset)
			continue;
		if (store != NULL || access->member != demand->member)
			return (false);
		store = access->instruction;
	}
	if (store == NULL) {
		struct pseudo *target =
		    strip_function_pointer_casts(call->func);
		struct pseudo *arg = strip_function_pointer_casts(
		    call_argument_pseudo(call, demand->argument));

		if (arg != NULL && (arg->type == PSEUDO_SYM ||
		    (arg->type == PSEUDO_REG && arg->def != NULL &&
		    arg->def->opcode == OP_LOAD)) &&
		    actual->analysis_object_type ==
		    LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY) {
			return (track_value_lookup_integer(
			    actual->key.analysis_object, offset,
			    demand->member, value));
		}
		if (target == NULL || target->type != PSEUDO_SYM ||
		    arg == NULL || arg->type != PSEUDO_ARG || arg->nr == 0)
			return (false);
		return (binding_environment_lookup_member(caller->bindings,
		    arg->nr - 1, demand->target_offset, value));
	}
	return ((store->target->type == PSEUDO_VAL ||
	    store->target->type == PSEUDO_ARG) &&
	    store_dominates_call(store, call) &&
	    context_pseudo_constant(caller, store->target, value));
}

/*
 * Project only unambiguous slots needed by the callee or its callees.
 */
static size_t
call_member_bindings(const struct function_context *caller,
    const struct instruction *call, const struct function_info *callee,
    const struct formal_binding *binding, struct formal_constant_binding *out)
{
	size_t count = 0;
	size_t index;

	for (index = 0; index < callee->member_demand_count; index++) {
		const struct member_demand *demand =
		    &callee->member_demands[index];
		long long value;

		if (demand->member == NULL ||
		    demand->argument != binding->argument ||
		    !tracked_member_value(caller, call,
		    binding->actual_identity, demand, &value))
			continue;
		out[count++] = (struct formal_constant_binding) {
			.argument = demand->argument,
			.is_member = true,
			.target_offset = demand->target_offset,
			.value = value
		};
	}
	return (count);
}

/*
 * Construct canonical pointer, callback, scalar discriminant and selected
 * member bindings.  Unknown values have no entry in the environment.
 */
static const struct binding_environment *
call_bindings(struct analysis *analysis,
    const struct function_context *caller, struct function_info *callee,
    const struct semantic_state *caller_state, const struct instruction *insn)
{
	struct symbol *type = function_type(callee);
	struct symbol *formal;
	struct derived_binding *derived_entries;
	struct formal_binding *entries;
	struct formal_target_binding *target_entries;
	struct formal_constant_binding *constant_entries;
	struct binding_environment *bindings;
	size_t formal_count = 0;
	size_t binding_count = 0;
	size_t derived_count;
	size_t target_count = 0;
	size_t constant_count = 0;
	size_t constant_capacity;
	size_t discriminant_index = 0;
	unsigned int argument = 0;
	bool existed;
	int error;

	if (type == NULL)
		die("callee has no function type");
	FOR_EACH_PTR(type->arguments, formal) {
		formal_count++;
	} END_FOR_EACH_PTR(formal);
	if (formal_count > UINT_MAX ||
	    formal_count > SIZE_MAX / sizeof (*entries))
		die("too many formal arguments");
	entries = calloc(formal_count, sizeof (*entries));
	if (entries == NULL && formal_count != 0)
		die("cannot allocate call bindings");
	derived_entries = calloc(callee->derived_protector_count,
	    sizeof (*derived_entries));
	if (derived_entries == NULL && callee->derived_protector_count != 0)
		die("cannot allocate derived call bindings");
	target_entries = calloc(formal_count, sizeof (*target_entries));
	if (target_entries == NULL && formal_count != 0)
		die("cannot allocate call target bindings");
	if (callee->member_demand_count >
	    SIZE_MAX - callee->discriminants.count)
		die("too many constant call bindings");
	constant_capacity = callee->discriminants.count +
	    callee->member_demand_count;
	constant_entries = calloc(constant_capacity,
	    sizeof (*constant_entries));
	if (constant_entries == NULL && constant_capacity != 0)
		die("cannot allocate constant call bindings");
	FOR_EACH_PTR(type->arguments, formal) {
		const struct call_target_set *targets;
		long long value;

		if (formal_is_pointer(formal)) {
			entries[binding_count].argument = argument;
			entries[binding_count].actual_identity =
			    call_argument_identity(analysis, caller, caller_state,
			    insn,
			    argument);
			if (callee->member_demand_count != 0)
				constant_count += call_member_bindings(caller,
				    insn, callee, &entries[binding_count],
				    &constant_entries[constant_count]);
			binding_count++;
		}
		targets = formal_is_function_pointer(formal) ?
		    call_argument_targets(caller, caller_state, insn,
		    argument) : NULL;
		if (targets != NULL) {
			target_entries[target_count].argument = argument;
			target_entries[target_count].actual_targets = targets;
			target_count++;
		}
		if (discriminant_index < callee->discriminants.count &&
		    callee->discriminants.arguments[discriminant_index] ==
		    argument) {
			if (call_argument_constant(caller, insn, argument,
			    &value)) {
				constant_entries[constant_count].argument =
				    argument;
				constant_entries[constant_count].value = value;
				constant_count++;
			}
			discriminant_index++;
		}
		argument++;
	} END_FOR_EACH_PTR(formal);
	derived_count = call_derived_bindings(callee, caller_state, insn,
	    derived_entries);
	statistics.call_binding_environments_find++;
	error = binding_environment_intern_complete(&callee->bindings, entries,
	    binding_count, derived_entries, derived_count, target_entries,
	    target_count, constant_entries, constant_count, &bindings,
	    &existed);
	free(entries);
	free(derived_entries);
	free(target_entries);
	free(constant_entries);
	if (error != 0)
		die("cannot intern call bindings: %s", strerror(error));
	if (existed)
		analysis->counts.binding_environments_reused++;
	else
		analysis->counts.binding_environments_created++;
	return (bindings);
}

/*
 * Import only exact caller targets which satisfy callback-load demands in the
 * callee.  Binding identities already express the actual object in canonical
 * caller coordinates, which are also used when the callee resolves accesses.
 */
static struct semantic_state *
project_stored_targets(struct analysis *analysis,
    struct function_info *callee, const struct binding_environment *bindings,
    const struct semantic_state *caller_state,
    struct semantic_state *callee_state)
{
	struct semantic_state *current = callee_state;
	size_t index;

	if (context_state_target_count(caller_state) == 0)
		return (current);
	for (index = 0; index < callee->stored_target_demand_count; index++) {
		const struct stored_target_demand *demand =
		    &callee->stored_target_demands[index];
		const struct lock_identity *actual =
		    binding_environment_lookup(bindings, demand->argument);
		const struct call_target_set *targets;
		struct visibility_region region;
		struct semantic_state *next;
		bool existed;
		int error;

		if (actual == NULL)
			continue;
		if ((demand->target_offset > 0 &&
		    actual->key.target_offset >
		    INT64_MAX - demand->target_offset) ||
		    (demand->target_offset < 0 &&
		    actual->key.target_offset <
		    INT64_MIN - demand->target_offset))
			die("stored target demand offset is out of range");
		region = (struct visibility_region) {
			.analysis_object = actual->key.analysis_object,
			.target_offset = actual->key.target_offset +
			    demand->target_offset,
			.target_length = demand->target_length
		};
		targets = context_state_targets(caller_state, region);
		if (targets == NULL)
			continue;
		error = context_state_set_targets(callee, current, region,
		    targets, &next, &existed);
		if (error != 0)
			die("cannot project stored callback target: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);
		current = next;
	}
	return (current);
}

/*
 * Apply command-owned assertions before the first body instruction.  Caller
 * contexts continue only when the imported state satisfies every assertion;
 * synthetic contexts seed each allowed mode just as source ASSERT() does.
 */
static void
record_context_entry(struct analysis *analysis,
    struct function_context *context, const struct semantic_state *state,
    const struct entry_lock_requirement *requirement)
{
	struct lock_identity *identity;
	unsigned int current_modes;
	unsigned int mode;
	bool composed;
	bool existed;
	int error;

	if (requirement == NULL) {
		record_point(analysis, context, context->function->ep->entry->bb,
		    first_live_instruction(context->function->ep->entry->bb),
		    state, false);
		return;
	}
	error = context_identity_intern(analysis, context, state,
	    requirement->key, requirement->object_type, &identity, &existed,
	    &composed);
	if (error != 0)
		die("cannot identify entry lock assertion: %s",
		    strerror(error));
	if (composed)
		analysis->counts.binding_identities_composed++;
	if (existed)
		analysis->counts.lock_identities_reused++;
	else
		analysis->counts.lock_identities_created++;
	current_modes = context_state_lock_modes(state, identity);
	if (current_modes == 0)
		current_modes = LOCKLINT_MODE_UNHELD;
	if (context->kind == FUNCTION_CONTEXT_CALLER) {
		if ((current_modes & requirement->asserted_modes) != 0) {
			record_context_entry(analysis, context, state,
			    requirement->next);
		}
		return;
	}
	if (current_modes != LOCKLINT_MODE_UNHELD &&
	    (current_modes & requirement->asserted_modes) != 0) {
		record_context_entry(analysis, context, state, requirement->next);
		return;
	}
	for (mode = LOCKLINT_MODE_UNHELD;
	    mode <= LOCKLINT_MODE_WRITER; mode <<= 1) {
		struct semantic_state *next;

		if ((requirement->asserted_modes & mode) == 0)
			continue;
		statistics.lock_assertion_semantic_states_find++;
		error = context_state_set_lock(context->function, state, identity,
		    mode == LOCKLINT_MODE_UNHELD ? 0 : mode, &next, &existed);
		if (error != 0)
			die("cannot apply entry lock assertion: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);
		record_context_entry(analysis, context, next,
		    requirement->next);
	}
}

/*
 * Analyze one possible callee independently.  Sharing the caller input state
 * preserves alternative target effects as separate successor states.
 */
static void
process_call_target(struct analysis *analysis,
    struct point_state *point_state,
    const struct semantic_state *caller_state,
    const struct semantic_state *call_state,
    struct function_info *callee_function, bool contract_model)
{
	struct function_context *caller_context = point_state->context;
	const struct binding_environment *bindings;
	struct function_context *callee_context;
	struct semantic_state *callee_state;
	struct continuation *continuation;
	struct provenance_edge *edge;
	struct analysis_point resume_point;
	bool context_existed;
	bool existed;
	int error;

	bindings = call_bindings(analysis, caller_context, callee_function,
	    caller_state, point_state->point.next_instruction);
	if (callee_function->async_entry && !contract_model) {
		statistics.root_semantic_states_find++;
		error = context_entry_state_intern(callee_function,
		    &callee_state, &existed);
		if (error != 0)
			die("cannot intern async entry state: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);

		statistics.call_contexts_find++;
		error = context_async_entry_create(callee_function, bindings,
		    callee_state, &callee_context, &context_existed);
		if (error != 0)
			die("cannot create async entry context: %s",
			    strerror(error));
		if (context_existed) {
			analysis->counts.contexts_reused++;
		} else {
			analysis->counts.contexts_created++;
			if (context_count(callee_function) == 1)
				analysis->counts.functions++;
		}

		statistics.call_provenance_edges_find++;
		error = provenance_edge_create(callee_context, caller_context,
		    point_state->point.next_instruction, &edge, &existed);
		if (error != 0)
			die("cannot record async entry provenance: %s",
			    strerror(error));
		if (existed)
			analysis->counts.provenance_edges_reused++;
		else
			analysis->counts.provenance_edges_created++;

		if (!context_existed) {
			record_context_entry(analysis, callee_context, callee_state,
			    callee_function->entry_lock_requirements);
		}
		resume_point = point_state->point;
		resume_point.next_instruction = next_live_instruction(
		    point_state->point.block,
		    point_state->point.next_instruction);
		record_analysis_point(analysis, caller_context, resume_point,
		    call_state, false);
		return;
	}
	statistics.call_import_semantic_states_find++;
	error = context_state_import(callee_function, call_state,
	    &callee_state, &existed);
	if (error != 0)
		die("cannot import callee state: %s", strerror(error));
	record_semantic_state(analysis, existed);
	callee_state = project_stored_targets(analysis,
	    callee_function, bindings, caller_state, callee_state);

	statistics.call_contexts_find++;
	if (contract_model ||
	    caller_context->kind == FUNCTION_CONTEXT_EFFECT_CALLER ||
	    caller_context->kind == FUNCTION_CONTEXT_EFFECT_CONTRACT) {
		error = context_effect_create(callee_function, bindings,
		    callee_state, &callee_context, &context_existed);
	} else {
		error = context_create(callee_function, bindings, callee_state,
		    &callee_context, &context_existed);
	}
	if (error != 0)
		die("cannot create callee context: %s", strerror(error));
	if (context_existed) {
		analysis->counts.contexts_reused++;
	} else {
		analysis->counts.contexts_created++;
		if (context_count(callee_function) == 1)
			analysis->counts.functions++;
	}

	statistics.call_provenance_edges_find++;
	error = provenance_edge_create(callee_context, caller_context,
	    point_state->point.next_instruction, &edge, &existed);
	if (error != 0)
		die("cannot record context provenance: %s", strerror(error));
	if (existed)
		analysis->counts.provenance_edges_reused++;
	else
		analysis->counts.provenance_edges_created++;

	resume_point = point_state->point;
	resume_point.next_instruction = next_live_instruction(
	    point_state->point.block, point_state->point.next_instruction);
	statistics.call_continuations_find++;
	error = dependency_continuation_create(callee_context, caller_context,
	    resume_point, call_state, bindings,
	    point_state->point.next_instruction->target, &continuation,
	    &existed);
	if (error != 0)
		die("cannot create call continuation: %s", strerror(error));
	if (existed)
		analysis->counts.continuations_reused++;
	else
		analysis->counts.continuations_created++;

	if (!context_existed) {
		record_context_entry(analysis, callee_context, callee_state,
		    callee_function->entry_lock_requirements);
	}
	record_reactivation(analysis, continuation);
}

static void
observe_indirect_call(struct analysis *analysis,
    struct function_context *context, struct instruction *instruction,
    bool modeled)
{
	struct indirect_call_observation key = {
		.instruction = instruction
	};
	struct indirect_call_observation *observation;
	avl_index_t where;

	if (!callgraph_indirect_call(context->function, instruction))
		return;
	observation = avl_find(&analysis->indirect_calls, &key, &where);
	if (observation == NULL) {
		observation = calloc(1, sizeof (*observation));
		if (observation == NULL)
			die("cannot allocate indirect call observation");
		observation->function = context->function;
		observation->instruction = instruction;
		avl_insert(&analysis->indirect_calls, observation, where);
	}
	if (modeled)
		observation->modeled = true;
	else
		observation->unmodeled = true;
}

static bool
alias_consumed_by_instruction(const void *source,
    const struct instruction *instruction)
{
	struct pseudo *pseudo = (struct pseudo *)source;
	struct pseudo_user *user;
	bool found = false;

	if (!has_use_list(pseudo) ||
	    instruction->opcode == OP_PTRCAST ||
	    instruction->opcode == OP_PHI)
		return (false);
	FOR_EACH_PTR(pseudo->users, user) {
		if (user->insn != instruction)
			return (false);
		found = true;
	} END_FOR_EACH_PTR(user);
	return (found);
}

static const struct semantic_state *
prune_consumed_aliases(struct analysis *analysis,
    struct function_context *context, const struct semantic_state *state,
    const struct instruction *instruction)
{
	const struct semantic_alias_set *aliases = state->aliases;
	const struct semantic_state *current = state;
	size_t index;

	for (index = 0; index < aliases->count; index++) {
		struct semantic_state *next;
		bool existed;
		int error;

		if (!alias_consumed_by_instruction(
		    aliases->entries[index].source, instruction))
			continue;
		error = context_state_remove_alias(context->function, current,
		    aliases->entries[index].source, &next, &existed);
		if (error != 0)
			die("cannot prune consumed return alias: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);
		current = next;
	}
	return (current);
}

static void
process_call(struct analysis *analysis, struct point_state *point_state,
    const struct semantic_state *caller_state)
{
	struct function_context *caller_context = point_state->context;
	const struct call_target_set *targets;
	struct function_info *representative;
	const struct semantic_state *call_state;
	struct semantic_state *cleared_state;
	struct analysis_point resume_point;
	size_t target_count;
	size_t target_index;
	bool existed;
	int error;

	targets = context_call_targets(caller_context, caller_state,
	    point_state->point.next_instruction);
	target_count = callgraph_target_set_count(targets);
	representative = callgraph_representative(caller_context->function,
	    point_state->point.next_instruction);
	observe_indirect_call(analysis, caller_context,
	    point_state->point.next_instruction, target_count != 0 ||
	    representative != NULL ||
	    callgraph_no_lock_effects(caller_context->function,
	    point_state->point.next_instruction));
	if (context_state_target_count(caller_state) == 0) {
		call_state = caller_state;
	} else {
		error = context_state_clear_targets(caller_context->function,
		    caller_state, &cleared_state, &existed);
		if (error != 0)
			die("cannot clear stored callback targets: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);
		call_state = cleared_state;
	}
	call_state = prune_consumed_aliases(analysis, caller_context, call_state,
	    point_state->point.next_instruction);
	if (target_count == 0 && representative == NULL) {
		resume_point = point_state->point;
		resume_point.next_instruction = next_live_instruction(
		    resume_point.block, resume_point.next_instruction);
		record_analysis_point(analysis, caller_context, resume_point,
		    call_state, false);
		return;
	}
	for (target_index = 0; target_index < target_count; target_index++) {
		process_call_target(analysis, point_state, caller_state,
		    call_state, callgraph_target_set_target(targets,
		    target_index), false);
	}
	if (target_count == 0 && representative != NULL)
		process_call_target(analysis, point_state, caller_state,
		    call_state, representative, true);
}

static struct instruction *
conditional_result_branch(struct basic_block *block,
    const struct instruction *operation)
{
	struct instruction *instruction;

	FOR_EACH_PTR(block->insns, instruction) {
		if (instruction->bb != NULL && instruction->opcode == OP_CBR &&
		    instruction->cond != NULL &&
		    instruction->cond->type == PSEUDO_REG &&
		    instruction->cond->def == operation)
			return (instruction);
	} END_FOR_EACH_PTR(instruction);
	return (NULL);
}

static bool
call_result_used(const struct instruction *instruction)
{
	return (has_use_list(instruction->target) &&
	    has_users(instruction->target));
}

static bool
process_lock_assertion(struct analysis *analysis,
    struct point_state *point_state)
{
	struct instruction *instruction = point_state->point.next_instruction;
	struct locklint_access access;
	struct lock_identity *identity;
	struct analysis_point next = point_state->point;
	unsigned int asserted_modes;
	unsigned int current_modes;
	unsigned int mode;
	bool composed;
	bool existed;
	int error;

	if (!locklint_get_assertion(point_state->context->function->tu,
	    instruction, &access, &asserted_modes))
		return (false);
	next.next_instruction =
	    next_live_instruction(point_state->point.block, instruction);
	if (access.root == NULL) {
		record_analysis_point(analysis, point_state->context, next,
		    point_state->state, false);
		return (true);
	}
	error = context_access_identity(analysis, point_state->context,
	    point_state->state, &access, &identity, &existed, &composed);
	if (error != 0)
		die("cannot identify lock assertion: %s", strerror(error));
	if (composed)
		analysis->counts.binding_identities_composed++;
	if (existed)
		analysis->counts.lock_identities_reused++;
	else
		analysis->counts.lock_identities_created++;
	record_lock_identity_role(identity, &access);
	locklint_order_classify_identity(identity, &access);

	current_modes = context_state_lock_modes(point_state->state, identity);
	if (current_modes == 0)
		current_modes = LOCKLINT_MODE_UNHELD;
	/*
	 * An assertion describes the state of every continuing execution.
	 * Preserve an already compatible state; otherwise refine the successful
	 * continuation below.  Caller diagnostics still inspect the state at
	 * the assertion and report a contradicted requirement.
	 */
	if ((current_modes & asserted_modes) != 0) {
		record_analysis_point(analysis, point_state->context, next,
		    point_state->state, false);
		return (true);
	}
	for (mode = LOCKLINT_MODE_UNHELD;
	    mode <= LOCKLINT_MODE_WRITER; mode <<= 1) {
		struct semantic_state *state;

		if ((asserted_modes & mode) == 0)
			continue;
		statistics.lock_assertion_semantic_states_find++;
		error = context_state_set_lock(point_state->context->function,
		    point_state->state, identity,
		    mode == LOCKLINT_MODE_UNHELD ? 0 : mode, &state, &existed);
		if (error != 0)
			die("cannot apply lock assertion: %s", strerror(error));
		record_semantic_state(analysis, existed);
		record_analysis_point(analysis, point_state->context, next,
		    state, false);
	}
	return (true);
}

static void
record_conditional_outcome(struct analysis *analysis,
    struct point_state *point_state, struct analysis_point next,
    const struct instruction *branch, bool nonzero,
    const struct semantic_state *state)
{
	if (branch != NULL) {
		next.conditional_instruction =
		    point_state->point.next_instruction;
		next.conditional_nonzero = nonzero;
	}
	record_analysis_point(analysis, point_state->context, next, state,
	    false);
}

/*
 * Observe ordinary rwlock predicates at the call, tagging only feasible
 * outcomes until their branch.  An opaque current-thread writer test supplies
 * observed ownership only on its true path, at the call rather than at a
 * later branch.  It is not an acquisition or an asserted caller requirement.
 * Other unknown queries and false paths retain their conservative state.
 */
static bool
process_rwlock_predicate(struct analysis *analysis,
    struct point_state *point_state)
{
	struct instruction *instruction = point_state->point.next_instruction;
	struct instruction *branch;
	struct locklint_access access;
	struct lock_identity *identity;
	struct analysis_point next = point_state->point;
	unsigned int positive_modes;
	unsigned int current_modes;
	bool may_observe_other_threads;
	bool composed;
	bool existed;
	int error;

	if (!locklint_get_rwlock_predicate(point_state->context->function->tu,
	    instruction, &access, &positive_modes, &may_observe_other_threads))
		return (false);
	branch = conditional_result_branch(point_state->point.block,
	    instruction);
	if (branch == NULL)
		return (false);
	next.next_instruction =
	    next_live_instruction(point_state->point.block, instruction);
	if (access.root == NULL) {
		record_analysis_point(analysis, point_state->context, next,
		    point_state->state, false);
		return (true);
	}
	error = context_access_identity(analysis, point_state->context,
	    point_state->state, &access, &identity, &existed, &composed);
	if (error != 0)
		die("cannot identify rwlock predicate: %s", strerror(error));
	if (composed)
		analysis->counts.binding_identities_composed++;
	if (existed)
		analysis->counts.lock_identities_reused++;
	else
		analysis->counts.lock_identities_created++;
	record_lock_identity_role(identity, &access);
	locklint_order_classify_identity(identity, &access);

	current_modes = context_state_lock_modes(point_state->state, identity);
	/*
	 * An untracked opaque pointer is not proof of an unheld concrete lock.
	 */
	if (current_modes == 0 && identity->analysis_object_type ==
	    LOCK_ANALYSIS_OBJECT_PSEUDO) {
		const struct semantic_state *true_state = point_state->state;

		if (positive_modes == LOCKLINT_MODE_WRITER &&
		    !may_observe_other_threads) {
			struct semantic_state *observed;

			error = context_state_set_lock(
			    point_state->context->function, point_state->state,
			    identity, LOCKLINT_MODE_WRITER, &observed,
			    &existed);
			if (error != 0)
				die("cannot record writer observation: %s",
				    strerror(error));
			record_semantic_state(analysis, existed);
			true_state = observed;
		}
		record_conditional_outcome(analysis, point_state, next, branch,
		    true, true_state);
		record_conditional_outcome(analysis, point_state, next, branch,
		    false, point_state->state);
		return (true);
	}
	if (current_modes == 0)
		current_modes = LOCKLINT_MODE_UNHELD;
	/* Local absence cannot exclude a reader or holder in another thread. */
	if ((current_modes & positive_modes) != 0 ||
	    (may_observe_other_threads &&
	    (current_modes & LOCKLINT_MODE_UNHELD) != 0))
		record_conditional_outcome(analysis, point_state, next, branch,
		    true, point_state->state);
	if ((current_modes & ~positive_modes) != 0)
		record_conditional_outcome(analysis, point_state, next, branch,
		    false, point_state->state);
	return (true);
}

/*
 * Preserve the possible results of a conditional lock operation.  A result
 * consumed by this block's branch remains tagged until that edge is selected;
 * otherwise both states continue without a condition.
 */
static bool
process_conditional_lock(struct analysis *analysis,
    struct point_state *point_state)
{
	struct instruction *instruction = point_state->point.next_instruction;
	struct locklint_access access;
	struct lock_identity *identity;
	struct instruction *branch;
	struct semantic_state *success_state;
	struct analysis_point next = point_state->point;
	enum locklint_lock_action action;
	enum locklint_lock_mode mode;
	unsigned int current_modes;
	bool composed;
	bool existed;
	int error;

	action = locklint_get_lock_action(point_state->context->function->tu,
	    instruction, &access, &mode);
	if (action != LOCKLINT_LOCK_TRY_ACQUIRE &&
	    action != LOCKLINT_LOCK_TRY_UPGRADE &&
	    action != LOCKLINT_LOCK_TRY_ACQUIRE_ZERO &&
	    action != LOCKLINT_LOCK_RESULT_ACQUIRE)
		return (false);
	branch = conditional_result_branch(point_state->point.block,
	    instruction);
	next.next_instruction =
	    next_live_instruction(point_state->point.block, instruction);
	if (access.root == NULL) {
		analysis->counts.lock_identities_unresolved++;
		record_analysis_point(analysis, point_state->context, next,
		    point_state->state, false);
		return (true);
	}
	error = context_access_identity(analysis, point_state->context,
	    point_state->state, &access, &identity, &existed, &composed);
	if (error != 0)
		die("cannot identify conditional lock operation: %s",
		    strerror(error));
	if (composed)
		analysis->counts.binding_identities_composed++;
	if (existed)
		analysis->counts.lock_identities_reused++;
	else
		analysis->counts.lock_identities_created++;
	record_lock_identity_role(identity, &access);
	locklint_order_classify_identity(identity, &access);

	current_modes = context_state_lock_modes(point_state->state, identity);
	if (action == LOCKLINT_LOCK_RESULT_ACQUIRE) {
		statistics.conditional_lock_semantic_states_find++;
		error = context_state_set_lock(point_state->context->function,
		    point_state->state, identity, LOCKLINT_MODE_MUTEX,
		    &success_state, &existed);
		if (error != 0)
			die("cannot apply mutex lock operation: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);
		if (branch != NULL) {
			record_conditional_outcome(analysis, point_state, next,
			    branch, false, success_state);
			record_conditional_outcome(analysis, point_state, next,
			    branch, true, point_state->state);
		} else if (call_result_used(instruction)) {
			record_analysis_point(analysis, point_state->context,
			    next, success_state, false);
			record_analysis_point(analysis, point_state->context,
			    next, point_state->state, false);
		} else {
			record_analysis_point(analysis, point_state->context,
			    next, success_state, false);
		}
		analysis->counts.lock_transitions_applied++;
		return (true);
	}
	if (action == LOCKLINT_LOCK_TRY_ACQUIRE_ZERO) {
		statistics.conditional_lock_semantic_states_find++;
		error = context_state_set_lock(point_state->context->function,
		    point_state->state, identity, LOCKLINT_MODE_MUTEX,
		    &success_state, &existed);
		if (error != 0)
			die("cannot apply conditional lock operation: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);
		record_conditional_outcome(analysis, point_state, next, branch,
		    false, success_state);
		record_conditional_outcome(analysis, point_state, next, branch,
		    true, success_state);
		record_conditional_outcome(analysis, point_state, next, branch,
		    true, point_state->state);
		analysis->counts.lock_transitions_applied++;
		return (true);
	}
	if ((action == LOCKLINT_LOCK_TRY_UPGRADE &&
	    (current_modes & LOCKLINT_MODE_READER) != 0) ||
	    (action == LOCKLINT_LOCK_TRY_ACQUIRE && current_modes == 0)) {
		statistics.conditional_lock_semantic_states_find++;
		error = context_state_set_lock(point_state->context->function,
		    point_state->state, identity,
		    action == LOCKLINT_LOCK_TRY_UPGRADE ?
		    LOCKLINT_MODE_WRITER : mode, &success_state, &existed);
		if (error != 0)
			die("cannot apply conditional lock operation: %s",
			    strerror(error));
		record_semantic_state(analysis, existed);
		record_conditional_outcome(analysis, point_state, next, branch,
		    true, success_state);
	}
	record_conditional_outcome(analysis, point_state, next, branch, false,
	    point_state->state);
	analysis->counts.lock_transitions_applied++;
	return (true);
}

/*
 * Track exact function values stored in canonical memory regions.  Every
 * unsupported value invalidates overlapping prior knowledge rather than
 * preserving a stale callback target.
 */
static const struct semantic_state *
apply_stored_targets(struct analysis *analysis, struct point_state *point_state,
    const struct semantic_state *current)
{
	struct instruction *instruction = point_state->point.next_instruction;
	struct locklint_access access;
	struct visibility_region region;
	const struct call_target_set *targets;
	struct semantic_state *state;
	bool available;
	bool composed;
	bool existed;
	int error;

	if (instruction->opcode != OP_STORE ||
	    !locklint_get_instruction_access(
	    point_state->context->function->tu, instruction, &access))
		return (current);
	error = context_access_region(point_state->context, current, &access,
	    &region, &available, &composed);
	if (error != 0)
		die("cannot identify function-pointer store: %s",
		    strerror(error));
	if (!available)
		return (current);
	targets = state_value_targets(point_state->context, current,
	    instruction->target);
	if (targets == NULL &&
	    !context_state_targets_overlap(current, region))
		return (current);
	error = context_state_set_targets(point_state->context->function,
	    current, region, targets, &state, &existed);
	if (error != 0)
		die("cannot apply function-pointer store: %s", strerror(error));
	record_semantic_state(analysis, existed);
	return (state);
}

/*
 * Calls, returns, memory accesses, and execution annotations either change
 * state or are observed after the fixed point.  Other instructions can be
 * crossed without retaining an intermediate point state.
 */
static bool
instruction_requires_point_state(struct instruction *instruction)
{
	switch (instruction->opcode) {
	case OP_CALL:
	case OP_RET:
	case OP_LOAD:
	case OP_STORE:
		return (true);
	default:
		return (locklint_get_execution_annotation(instruction) !=
		    LOCKLINT_EXECUTION_NONE);
	}
}

/*
 * Advance one point to the next retained instruction, or fan a block-exit
 * state out to its CFG successors.  Joins and loop headers remain canonical
 * queued facts, while irrelevant straight-line instructions are crossed
 * locally without changing the semantic state or conditional metadata.
 */
static void
process_point(struct analysis *analysis, struct point_state *point_state)
{
	struct analysis_point point = point_state->point;

	if (point.next_instruction != NULL) {
		if (point.next_instruction->opcode == OP_RET) {
			publish_exit(analysis, point_state);
			return;
		}
		if (point.next_instruction->opcode == OP_CALL) {
			const struct semantic_state *state;

			if (process_lock_assertion(analysis, point_state))
				return;
			if (process_rwlock_predicate(analysis, point_state))
				return;
			if (process_conditional_lock(analysis, point_state))
				return;
			state = apply_lock_event(analysis, point_state);
			if (state == NULL)
				return;

			process_call(analysis, point_state, state);
			return;
		}
		do {
			statistics.fast_forwarded_instructions++;
			point.next_instruction = next_live_instruction(point.block,
			    point.next_instruction);
		} while (point.next_instruction != NULL &&
		    !instruction_requires_point_state(point.next_instruction));
		/*
		 * Apply the effects of the retained instruction just crossed.
		 * point.next_instruction is its successor and may be NULL.
		 */
		record_analysis_point(analysis, point_state->context, point,
		    point_state->point.next_instruction->opcode == OP_STORE ?
		    apply_stored_targets(analysis, point_state,
		    apply_visibility_event(analysis, point_state)) :
		    apply_visibility_event(analysis, point_state), false);
		return;
	}

	{
		struct basic_block *child;
		struct instruction *branch = NULL;
		struct instruction *value_branch =
		    last_instruction(point.block->insns);
		bool branch_truth = false;
		bool branch_truth_known = false;
		const struct semantic_state *edge_state = point_state->state;

		if (point.conditional_instruction != NULL)
			branch = conditional_result_branch(point.block,
			    point.conditional_instruction);
		if (branch == NULL && value_branch != NULL &&
		    value_branch->bb != NULL &&
		    value_branch->opcode == OP_CBR) {
			branch_truth_known = state_pseudo_truth(
			    point_state->context, point_state->state,
			    value_branch->cond,
			    &branch_truth);
		}
		if (value_branch != NULL && value_branch->bb != NULL &&
		    value_branch->opcode == OP_CBR) {
			edge_state = prune_consumed_aliases(analysis,
			    point_state->context, edge_state, value_branch);
		}

		FOR_EACH_PTR(point.block->children, child) {
			struct analysis_point child_point = {
				.block = child,
				.next_instruction = first_live_instruction(child)
			};
			const struct semantic_state *child_state;

			if (branch != NULL &&
			    ((child == branch->bb_true) !=
			    point.conditional_nonzero))
				continue;
			if (branch_truth_known &&
			    ((child == value_branch->bb_true) != branch_truth))
				continue;
			child_state = apply_phi_aliases(analysis,
			    point_state->context, point_state->point.block,
			    edge_state, child);
			if (branch == NULL) {
				child_point.conditional_instruction =
				    point.conditional_instruction;
				child_point.conditional_nonzero =
				    point.conditional_nonzero;
			}
			record_analysis_point(analysis, point_state->context,
			    child_point, child_state,
			    domtree_dominates(child, point.block));
		} END_FOR_EACH_PTR(child);
	}
}

static void
seed_root(struct analysis *analysis, struct function_info *function)
{
	struct binding_environment *bindings;
	struct function_context *context;
	struct semantic_state *state;
	bool existed;
	int error;

	analysis->counts.roots++;
	statistics.root_binding_environments_find++;
	error = binding_environment_intern(&function->bindings, NULL, 0,
	    NULL, 0, &bindings, &existed);
	if (error != 0)
		die("cannot intern root bindings: %s", strerror(error));
	if (existed)
		analysis->counts.binding_environments_reused++;
	else
		analysis->counts.binding_environments_created++;
	statistics.root_semantic_states_find++;
	if (function->entry_no_competing_threads) {
		error = context_empty_state_intern(function, &state, &existed);
	} else {
		error = context_entry_state_intern(function, &state, &existed);
	}
	if (error != 0)
		die("cannot intern root state: %s", strerror(error));
	record_semantic_state(analysis, existed);

	statistics.root_contexts_find++;
	error = context_root_create(function, bindings, state, &context,
	    &existed);
	if (error != 0)
		die("cannot create root context: %s", strerror(error));
	if (existed) {
		analysis->counts.contexts_reused++;
	} else {
		analysis->counts.contexts_created++;
		if (context_count(function) == 1)
			analysis->counts.functions++;
	}
	record_context_entry(analysis, context, state,
	    function->entry_lock_requirements);
}

/*
 * Record one distinct contract entry and schedule its body once.
 */
static void
seed_effect_context(struct analysis *analysis, struct function_info *function,
    const struct binding_environment *bindings,
    const struct semantic_state *state)
{
	struct function_context *context;
	bool existed;
	int error;

	statistics.effect_contexts_find++;
	error = context_effect_contract_create(function, bindings, state,
	    &context, &existed);
	if (error != 0)
		die("cannot create effect contract context: %s",
		    strerror(error));
	if (existed) {
		analysis->counts.contexts_reused++;
		return;
	}
	analysis->counts.contexts_created++;
	if (context_count(function) == 1)
		analysis->counts.functions++;
	record_context_entry(analysis, context, state,
	    function->entry_lock_requirements);
}

static void
seed_empty_effect_context(struct analysis *analysis,
    struct function_info *function)
{
	struct binding_environment *bindings;
	struct semantic_state *state;
	bool existed;
	int error;

	statistics.effect_binding_environments_find++;
	error = binding_environment_intern(&function->bindings, NULL, 0,
	    NULL, 0, &bindings, &existed);
	if (error != 0)
		die("cannot intern contract comparison bindings: %s",
		    strerror(error));
	if (existed)
		analysis->counts.binding_environments_reused++;
	else
		analysis->counts.binding_environments_created++;
	statistics.effect_semantic_states_find++;
	error = context_entry_state_intern(function, &state, &existed);
	if (error != 0)
		die("cannot intern contract comparison state: %s",
		    strerror(error));
	record_semantic_state(analysis, existed);
	seed_effect_context(analysis, function, bindings, state);
}

static void
seed_contract_target(const struct callgraph_contract_target *target,
    void *argument)
{
	struct analysis *analysis = argument;

	if (target->target->root_reasons == 0)
		seed_empty_effect_context(analysis, target->target);
	if (target->representative != NULL &&
	    target->representative->root_reasons == 0)
		seed_empty_effect_context(analysis, target->representative);
}

/*
 * Visit exact callback assignments retained in returned operation profiles.
 * Profile entries retain the store instruction so canonical member identity
 * and assignment provenance need not be duplicated in the profile.
 */
static void
for_each_operation_contract_target(callgraph_contract_target_f visitor,
    void *argument)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct operation_family_profile *profile;

		if (function->operation_family_profile_count == 0)
			continue;
		for (profile = avl_first(&function->operation_family_profiles);
		    profile != NULL;
		    profile = AVL_NEXT(&function->operation_family_profiles,
		    profile)) {
			struct operation_family_entry *entry;

			for (entry = avl_first(&profile->entries);
			    entry != NULL;
			    entry = AVL_NEXT(&profile->entries, entry)) {
				struct callgraph_member_contract contract;
				struct locklint_access access;
				const struct type_member *member;
				size_t target_index;

				if (entry->assignment == NULL ||
				    !locklint_get_instruction_access(function->tu,
				    entry->assignment, &access) ||
				    access.member == NULL ||
				    (member = type_member_lookup_exact(
				    access.member)) == NULL)
					continue;
				callgraph_member_contract(member, &contract);
				for (target_index = 0;
				    target_index < callgraph_target_set_count(
				    entry->targets); target_index++) {
					struct callgraph_contract_target target = {
						.member = member,
						.target =
						    callgraph_target_set_target(
						    entry->targets,
						    target_index),
						.representative =
						    contract.representative,
						.target_position =
						    &entry->assignment->pos,
						.contract_file = contract.file,
						.contract_line = contract.line,
						.explicit_no_lock_effects =
						    contract.
						    explicit_no_lock_effects
					};

					visitor(&target, argument);
				}
			}
		}
	}
	callgraph_iter_close(iterator);
}

/*
 * Acquisition contracts start with their target unheld.  A generic release
 * contract must hold for each definite ownership mode, so each declared
 * release target gets separate mutex, reader, and writer entry contexts.
 * Other release targets remain unheld, avoiding a Cartesian product.
 */
static void
seed_effect_contracts(struct analysis *analysis,
    struct function_info *function)
{
	struct binding_environment *bindings = NULL;
	struct semantic_state *state = NULL;
	struct basic_block *block;
	bool existed;
	int error;

	FOR_EACH_PTR(function->ep->bbs, block) {
		struct instruction *instruction;

		FOR_EACH_PTR(block->insns, instruction) {
			struct locklint_access access;
			struct lock_identity *identity;
			enum locklint_declared_lock_effect effect;
			const char *description;
			unsigned int mode;
			bool acquisition;
			bool transition;

			if (instruction->bb == NULL ||
			    !locklint_get_declared_lock_effect(function->tu,
			    instruction, &effect, &access))
				continue;
			acquisition = declared_acquisition_mode(effect, &mode,
			    &description);
			transition = declared_transition_modes(effect, &mode,
			    NULL, NULL);
			if (!acquisition &&
			    effect != LOCKLINT_DECLARED_LOCK_RELEASED &&
			    !transition)
				continue;
			if (bindings == NULL) {
				statistics.effect_binding_environments_find++;
				error = binding_environment_intern(
				    &function->bindings, NULL, 0, NULL, 0,
				    &bindings, &existed);
				if (error != 0)
					die("cannot intern effect contract "
					    "bindings: %s", strerror(error));
				if (existed)
					analysis->counts.
					    binding_environments_reused++;
				else
					analysis->counts.
					    binding_environments_created++;
				statistics.effect_semantic_states_find++;
				error = context_entry_state_intern(function, &state,
				    &existed);
				if (error != 0)
					die("cannot intern effect contract state: "
					    "%s", strerror(error));
				record_semantic_state(analysis, existed);
			}
			{
				struct lock_identity_key key;
				enum lock_analysis_object_type object_type;

				error = function_access_coordinates(function,
				    &access, &key, &object_type);
				if (error == 0) {
					error = lock_identity_intern(
					    analysis->lock_identities, key,
					    object_type, &identity, &existed);
				}
			}
			if (error != 0)
				die("cannot identify declared lock effect: %s",
				    strerror(error));
			if (existed)
				analysis->counts.lock_identities_reused++;
			else
				analysis->counts.lock_identities_created++;
			record_lock_identity_role(identity, &access);
			locklint_order_classify_identity(identity, &access);
			if (acquisition) {
				seed_effect_context(analysis, function, bindings,
				    state);
			} else if (effect ==
			    LOCKLINT_DECLARED_LOCK_RELEASED) {
				for (mode = LOCKLINT_MODE_MUTEX;
				    mode <= LOCKLINT_MODE_WRITER; mode <<= 1) {
					struct semantic_state *held;

					statistics.effect_semantic_states_find++;
					error = context_state_set_lock(function,
					    state, identity, mode, &held, &existed);
					if (error != 0)
						die("cannot create release contract "
						    "state: %s", strerror(error));
					record_semantic_state(analysis, existed);
					seed_effect_context(analysis, function,
					    bindings, held);
				}
			} else {
				struct semantic_state *held;

				statistics.effect_semantic_states_find++;
				error = context_state_set_lock(function, state,
				    identity, mode, &held, &existed);
				if (error != 0)
					die("cannot create transition contract "
					    "state: %s", strerror(error));
				record_semantic_state(analysis, existed);
				seed_effect_context(analysis, function, bindings,
				    held);
			}
		} END_FOR_EACH_PTR(instruction);
	} END_FOR_EACH_PTR(block);
}

static void
seed_initial_contexts(struct analysis *analysis)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		seed_effect_contracts(analysis, function);
		if (function->root_reasons != 0)
			seed_root(analysis, function);
	}
	callgraph_iter_close(iterator);
	if (analysis->check_locks) {
		callgraph_for_each_contract_target(seed_contract_target, analysis);
		for_each_operation_contract_target(seed_contract_target,
		    analysis);
	}
}

enum contract_acquisition_role {
	CONTRACT_ACQUISITION_FORMAL,
	CONTRACT_ACQUISITION_RETURN
};

struct contract_acquisition {
	enum contract_acquisition_role role;
	unsigned int argument;
	int64_t offset;
	unsigned int mode;
};

struct contract_acquisition_summary {
	struct contract_acquisition entries[LOCKLINT_MAX_TRACKED_LOCKS];
	size_t count;
	bool complete;
};

static int
compare_contract_acquisition(const void *left_arg, const void *right_arg)
{
	const struct contract_acquisition *left = left_arg;
	const struct contract_acquisition *right = right_arg;

	if (left->role != right->role)
		return (left->role < right->role ? -1 : 1);
	if (left->argument != right->argument)
		return (left->argument < right->argument ? -1 : 1);
	if (left->offset != right->offset)
		return (left->offset < right->offset ? -1 : 1);
	if (left->mode != right->mode)
		return (left->mode < right->mode ? -1 : 1);
	return (0);
}

static bool
contract_acquisition_equal(const struct contract_acquisition_summary *left,
    const struct contract_acquisition_summary *right)
{
	size_t index;

	if (!left->complete || !right->complete ||
	    left->count != right->count)
		return (false);
	for (index = 0; index < left->count; index++) {
		if (compare_contract_acquisition(&left->entries[index],
		    &right->entries[index]) != 0)
			return (false);
	}
	return (true);
}

static bool
returned_lock_identity(const struct lock_identity *identity,
    const struct context_exit *exit)
{
	if (identity->analysis_object_type != LOCK_ANALYSIS_OBJECT_PSEUDO ||
	    exit->return_value == NULL ||
	    exit->return_value->type == PSEUDO_VOID)
		return (false);
	return (same_pseudo_expression(NULL,
	    (struct pseudo *)identity->key.analysis_object,
	    exit->return_value, 0));
}

static void
summarize_contract_exit(const struct function_context *context,
    const struct context_exit *exit,
    struct contract_acquisition_summary *summary)
{
	size_t index;

	memset(summary, 0, sizeof (*summary));
	summary->complete = true;
	for (index = 0; index < exit->state->locks->count; index++) {
		const struct semantic_lock_state *lock =
		    &exit->state->locks->entries[index];
		struct contract_acquisition acquisition = {
			.offset = lock->lock->key.target_offset,
			.mode = lock->modes
		};

		if (identity_formal_argument(context->function,
		    lock->lock->key, lock->lock->analysis_object_type,
		    &acquisition.argument)) {
			acquisition.role = CONTRACT_ACQUISITION_FORMAL;
		} else if (returned_lock_identity(lock->lock, exit)) {
			acquisition.role = CONTRACT_ACQUISITION_RETURN;
		} else {
			continue;
		}
		if (summary->count == LOCKLINT_MAX_TRACKED_LOCKS) {
			summary->complete = false;
			return;
		}
		summary->entries[summary->count++] = acquisition;
	}
	qsort(summary->entries, summary->count, sizeof (*summary->entries),
	    compare_contract_acquisition);
}

static bool
summarize_contract_contexts(struct function_info *function,
    enum function_context_kind kind,
    struct contract_acquisition_summary *summary)
{
	struct function_context *context;
	bool found_context = false;
	bool found_exit = false;

	memset(summary, 0, sizeof (*summary));
	for (context = avl_first(&function->contexts.contexts);
	    context != NULL;
	    context = AVL_NEXT(&function->contexts.contexts, context)) {
		struct context_exit *exit;

		if (context->kind != kind ||
		    context->bindings->count != 0 ||
		    context->bindings->derived_count != 0 ||
		    context->bindings->target_count != 0 ||
		    context_state_lock_count(context->entry_state) != 0)
			continue;
		found_context = true;
		SLIST_FOREACH(exit, &context->exits, link) {
			struct contract_acquisition_summary current;

			summarize_contract_exit(context, exit, &current);
			if (!found_exit) {
				*summary = current;
				found_exit = true;
			} else if (!contract_acquisition_equal(summary,
			    &current)) {
				summary->complete = false;
				return (true);
			}
		}
	}
	summary->complete = found_context && found_exit && summary->complete;
	return (found_context);
}

static void
summarize_contract_acquisitions(struct function_info *function,
    struct contract_acquisition_summary *summary)
{
	if (summarize_contract_contexts(function,
	    FUNCTION_CONTEXT_EFFECT_CONTRACT, summary))
		return;
	(void) summarize_contract_contexts(function, FUNCTION_CONTEXT_ROOT,
	    summary);
}

static void
seed_fallback_contract_target(
    const struct callgraph_contract_target *target, void *argument)
{
	struct analysis *analysis = argument;
	struct contract_acquisition_summary summary;

	if (target->target->root_reasons != 0 &&
	    !summarize_contract_contexts(target->target,
	    FUNCTION_CONTEXT_EFFECT_CONTRACT, &summary) &&
	    (!summarize_contract_contexts(target->target,
	    FUNCTION_CONTEXT_ROOT, &summary) || !summary.complete))
		seed_empty_effect_context(analysis, target->target);
	if (target->representative != NULL &&
	    target->representative->root_reasons != 0 &&
	    !summarize_contract_contexts(target->representative,
	    FUNCTION_CONTEXT_EFFECT_CONTRACT, &summary) &&
	    (!summarize_contract_contexts(target->representative,
	    FUNCTION_CONTEXT_ROOT, &summary) || !summary.complete))
		seed_empty_effect_context(analysis, target->representative);
}

/*
 * Root analysis is sufficient when it reaches a complete, uniform exact-exit
 * summary.  Otherwise isolate contract observation from contexts shared with
 * unrelated callers by scheduling a dedicated effect context.
 */
static void
seed_fallback_contract_contexts(struct analysis *analysis)
{
	callgraph_for_each_contract_target(seed_fallback_contract_target,
	    analysis);
	for_each_operation_contract_target(seed_fallback_contract_target,
	    analysis);
}

static char *
contract_member_selector(const struct type_member *member)
{
	const struct ll_type *owner = type_member_owner(member);
	struct symbol *owner_type = type_representative(owner);
	struct symbol *member_symbol = member->representative;
	const char *type_name;
	const char *member_name;
	char *selector;
	size_t length;

	if (owner_type == NULL || owner_type->ident == NULL ||
	    member_symbol == NULL || member_symbol->ident == NULL)
		return (NULL);
	type_name = show_ident(owner_type->ident);
	member_name = show_ident(member_symbol->ident);
	length = strlen(type_name) + 2 + strlen(member_name) + 1;
	selector = malloc(length);
	if (selector == NULL)
		die("cannot allocate contract member selector");
	(void) snprintf(selector, length, "%s::%s", type_name, member_name);
	return (selector);
}

static const char *
contract_mode_name(unsigned int mode)
{
	switch (mode) {
	case LOCKLINT_MODE_MUTEX:
		return ("mutex");
	case LOCKLINT_MODE_READER:
		return ("reader");
	case LOCKLINT_MODE_WRITER:
		return ("writer");
	default:
		return ("non-definite");
	}
}

static void
describe_contract_summary(struct position position, const char *kind,
    const struct contract_acquisition_summary *summary)
{
	size_t index;

	if (!summary->complete) {
		locklint_info(position, "%s acquisitions are not identical on "
		    "every exact return", kind);
		return;
	}
	if (summary->count == 0) {
		locklint_info(position, "%s acquisitions: none", kind);
		return;
	}
	for (index = 0; index < summary->count; index++) {
		const struct contract_acquisition *acquisition =
		    &summary->entries[index];

		if (acquisition->role == CONTRACT_ACQUISITION_FORMAL) {
			locklint_info(position, "%s acquisition: %s lock at "
			    "formal argument %u offset %lld", kind,
			    contract_mode_name(acquisition->mode),
			    acquisition->argument + 1,
			    (long long)acquisition->offset);
		} else {
			locklint_info(position, "%s acquisition: %s lock at "
			    "returned object offset %lld", kind,
			    contract_mode_name(acquisition->mode),
			    (long long)acquisition->offset);
		}
	}
}

static void
diagnose_contract_target(const struct callgraph_contract_target *target,
    void *argument)
{
	struct contract_acquisition_summary observed;
	struct contract_acquisition_summary expected = {
		.complete = true
	};
	struct position position;
	char *selector;

	(void) argument;
	summarize_contract_acquisitions(target->target, &observed);
	if (target->representative != NULL)
		summarize_contract_acquisitions(target->representative, &expected);
	if (contract_acquisition_equal(&observed, &expected))
		return;
	selector = contract_member_selector(target->member);
	if (selector == NULL)
		return;
	position = target->target_position != NULL ?
	    *target->target_position : target->target->ep->name->pos;
	locklint_warning(LOCKLINT_DIAG_FUNCTION_CONTRACT_MISMATCH, position,
	    "function '%s' has lock acquisitions inconsistent with contract "
	    "for '%s'", function_name(target->target), selector);
	describe_contract_summary(position, "observed", &observed);
	describe_contract_summary(position, "required", &expected);
	if (target->target_file != NULL) {
		locklint_info(position, "target declared at %s:%lu",
		    target->target_file, target->target_line);
	}
	if (target->contract_file != NULL) {
		locklint_info(position, "contract declared at %s:%lu",
		    target->contract_file, target->contract_line);
	}
	free(selector);
}

static void
diagnose_function_contracts(struct analysis *analysis)
{
	callgraph_for_each_contract_target(diagnose_contract_target, analysis);
	for_each_operation_contract_target(diagnose_contract_target, analysis);
}

static struct lock_identity *
declared_return_identity(struct analysis *analysis,
    const struct function_context *context, const struct context_exit *exit,
    const struct lock_identity *declared)
{
	struct lock_identity_key key;
	struct lock_identity *identity;
	enum lock_analysis_object_type object_type;
	unsigned int argument;
	bool composed;
	bool existed;
	int error;

	if (declared->analysis_object_type != LOCK_ANALYSIS_OBJECT_SYMBOL ||
	    identity_formal_argument(context->function, declared->key,
	    declared->analysis_object_type, &argument) ||
	    binding_contains_analysis_object(context->bindings,
	    declared->key.analysis_object) ||
	    exit->return_value == NULL ||
	    exit->return_value->type == PSEUDO_VOID)
		return (NULL);
	key = declared->key;
	key.analysis_object = exit->return_value;
	object_type = LOCK_ANALYSIS_OBJECT_PSEUDO;
	error = context_identity_intern(analysis, context, exit->state, key,
	    object_type, &identity, &existed, &composed);
	if (error != 0)
		die("cannot identify declared return lock: %s",
		    strerror(error));
	return (identity);
}

static void
diagnose_declared_acquisition(struct analysis *analysis,
    struct function_info *function, struct instruction *instruction,
    enum locklint_declared_lock_effect effect,
    const struct locklint_access *access)
{
	struct function_context *context;
	struct lock_identity *identity;
	const char *description;
	char *name;
	unsigned int expected_mode;
	size_t valid = 0;
	size_t invalid = 0;
	bool composed;
	bool existed;
	int error;

	if (!declared_acquisition_mode(effect, &expected_mode, &description))
		return;
	statistics.declared_effect_contexts_enum++;
	for (context = avl_first(&function->contexts.contexts);
	    context != NULL;
	    context = AVL_NEXT(&function->contexts.contexts, context)) {
		struct context_exit *exit;

		if (context->kind != FUNCTION_CONTEXT_EFFECT_CONTRACT)
			continue;
		error = context_access_identity(analysis, context,
		    context->entry_state, access,
		    &identity, &existed, &composed);
		if (error != 0)
			die("cannot identify declared acquisition diagnostic: %s",
			    strerror(error));
		if (!existed)
			die("declared acquisition identity was not seeded");
		if (context_state_lock_count(context->entry_state) != 0)
			continue;
		SLIST_FOREACH(exit, &context->exits, link) {
			struct lock_identity *exit_identity =
			    declared_return_identity(analysis, context, exit,
			    identity);

			if (exit_identity == NULL)
				exit_identity = identity;
			if (context_state_lock_modes(exit->state, exit_identity) ==
			    expected_mode)
				valid++;
			else
				invalid++;
		}
		if (SLIST_EMPTY(&context->exits))
			invalid++;
	}
	name = locklint_access_name(access);
	if (invalid != 0 && valid == 0) {
		locklint_warning(LOCKLINT_DIAG_DECLARED_LOCK_EFFECT,
		    instruction->pos, "function '%s' does not establish "
		    "declared %s of lock '%s'", function_name(function),
		    description, name);
	} else if (invalid != 0) {
		locklint_warning(LOCKLINT_DIAG_DECLARED_LOCK_EFFECT,
		    instruction->pos, "declared %s of lock '%s' is not "
		    "established on every return from '%s'", description,
		    name, function_name(function));
	}
	free(name);
}

static void
diagnose_declared_release(struct analysis *analysis,
    struct function_info *function, struct instruction *instruction,
    const struct locklint_access *access)
{
	struct function_context *context;
	struct lock_identity *identity;
	char *name;
	size_t valid = 0;
	size_t invalid = 0;
	bool composed;
	bool existed;
	int error;

	statistics.declared_effect_contexts_enum++;
	for (context = avl_first(&function->contexts.contexts);
	    context != NULL;
	    context = AVL_NEXT(&function->contexts.contexts, context)) {
		struct context_exit *exit;
		unsigned int entry_modes;

		if (context->kind != FUNCTION_CONTEXT_EFFECT_CONTRACT)
			continue;
		error = context_access_identity(analysis, context,
		    context->entry_state, access,
		    &identity, &existed, &composed);
		if (error != 0)
			die("cannot identify declared release diagnostic: %s",
			    strerror(error));
		if (!existed)
			die("declared release identity was not seeded");
		entry_modes = context_state_lock_modes(context->entry_state,
		    identity);
		if (entry_modes != LOCKLINT_MODE_MUTEX &&
		    entry_modes != LOCKLINT_MODE_READER &&
		    entry_modes != LOCKLINT_MODE_WRITER)
			continue;
		SLIST_FOREACH(exit, &context->exits, link) {
			if (context_state_lock_modes(exit->state, identity) == 0)
				valid++;
			else
				invalid++;
		}
		if (SLIST_EMPTY(&context->exits))
			invalid++;
	}
	name = locklint_access_name(access);
	if (invalid != 0 && valid == 0) {
		locklint_warning(LOCKLINT_DIAG_DECLARED_LOCK_EFFECT,
		    instruction->pos, "function '%s' does not establish "
		    "declared release of lock '%s'", function_name(function),
		    name);
	} else if (invalid != 0) {
		locklint_warning(LOCKLINT_DIAG_DECLARED_LOCK_EFFECT,
		    instruction->pos, "declared release of lock '%s' is not "
		    "established on every return from '%s'", name,
		    function_name(function));
	}
	free(name);
}

static void
diagnose_declared_transition(struct analysis *analysis,
    struct function_info *function, struct instruction *instruction,
    enum locklint_declared_lock_effect effect,
    const struct locklint_access *access)
{
	struct function_context *context;
	struct lock_identity *identity;
	const char *description;
	char *name;
	unsigned int entry_mode;
	unsigned int exit_mode;
	size_t valid = 0;
	size_t invalid = 0;
	bool composed;
	bool existed;
	int error;

	if (!declared_transition_modes(effect, &entry_mode, &exit_mode,
	    &description))
		return;
	statistics.declared_effect_contexts_enum++;
	for (context = avl_first(&function->contexts.contexts);
	    context != NULL;
	    context = AVL_NEXT(&function->contexts.contexts, context)) {
		struct context_exit *exit;

		if (context->kind != FUNCTION_CONTEXT_EFFECT_CONTRACT)
			continue;
		error = context_access_identity(analysis, context,
		    context->entry_state, access,
		    &identity, &existed, &composed);
		if (error != 0)
			die("cannot identify declared transition diagnostic: %s",
			    strerror(error));
		if (!existed)
			die("declared transition identity was not seeded");
		if (context_state_lock_modes(context->entry_state, identity) !=
		    entry_mode)
			continue;
		SLIST_FOREACH(exit, &context->exits, link) {
			unsigned int modes =
			    context_state_lock_modes(exit->state, identity);

			if ((modes & exit_mode) != 0)
				valid++;
			if (modes != exit_mode)
				invalid++;
		}
		if (SLIST_EMPTY(&context->exits))
			invalid++;
	}
	name = locklint_access_name(access);
	if (invalid != 0 && valid == 0) {
		locklint_warning(LOCKLINT_DIAG_DECLARED_LOCK_EFFECT,
		    instruction->pos, "function '%s' does not establish "
		    "declared %s of lock '%s'", function_name(function),
		    description, name);
	} else if (invalid != 0) {
		locklint_warning(LOCKLINT_DIAG_DECLARED_LOCK_EFFECT,
		    instruction->pos, "declared %s of lock '%s' is not "
		    "established on every return from '%s'", description,
		    name, function_name(function));
	}
	free(name);
}

static void
diagnose_declared_lock_effects(struct analysis *analysis)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct basic_block *block;

		FOR_EACH_PTR(function->ep->bbs, block) {
			struct instruction *instruction;

			FOR_EACH_PTR(block->insns, instruction) {
				struct locklint_access access;
				enum locklint_declared_lock_effect effect;

				if (instruction->bb == NULL ||
				    !locklint_get_declared_lock_effect(
				    function->tu, instruction, &effect, &access))
					continue;
				if (effect ==
				    LOCKLINT_DECLARED_LOCK_RELEASED) {
					diagnose_declared_release(analysis,
					    function, instruction, &access);
				} else if (effect ==
				    LOCKLINT_DECLARED_LOCK_UPGRADED ||
				    effect ==
				    LOCKLINT_DECLARED_LOCK_DOWNGRADED) {
					diagnose_declared_transition(analysis,
					    function, instruction, effect,
					    &access);
				} else {
					diagnose_declared_acquisition(analysis,
					    function, instruction, effect,
					    &access);
				}
			} END_FOR_EACH_PTR(instruction);
		} END_FOR_EACH_PTR(block);
	}
	callgraph_iter_close(iterator);
}

static void
distribution_add(struct distribution *distribution, size_t count,
    const struct function_info *owner)
{
	bool first = distribution->samples == 0;
	size_t upper = 1;
	size_t index;

	if (distribution->samples == SIZE_MAX ||
	    count > SIZE_MAX - distribution->total)
		die("analysis distribution counter overflow");
	distribution->samples++;
	distribution->total += count;
	if (first || count > distribution->maximum) {
		distribution->maximum = count;
		distribution->maximum_owner = owner;
	}
	if (count == 0) {
		distribution->buckets[0]++;
		return;
	}
	for (index = 1; index <= DISTRIBUTION_POWER_BUCKETS; index++) {
		if (count <= upper) {
			distribution->buckets[index]++;
			return;
		}
		upper = upper * 2 + 1;
	}
	distribution->overflow++;
}

static void
memory_add(size_t *total, size_t count, size_t size)
{
	if (count > (SIZE_MAX - *total) / size)
		die("retained collection memory estimate overflow");
	*total += count * size;
}

static bool
same_analysis_point(const struct point_state *left,
    const struct point_state *right)
{
	return (left->point.block == right->point.block &&
	    left->point.next_instruction == right->point.next_instruction);
}

struct lock_transition_observation {
	struct function_context *context;
	struct instruction *instruction;
	struct locklint_access access;
	enum locklint_lock_action action;
	size_t valid;
	size_t uncertain;
	size_t invalid;
};

struct lock_transition_finding {
	struct function_info *callee_function;
	struct instruction *call_instruction;
	struct instruction *transition_instruction;
	struct locklint_access access;
	enum locklint_lock_action action;
	size_t valid;
	size_t uncertain;
	size_t invalid;
	avl_node_t by_origin;
};

static int
compare_transition_position(struct position left, struct position right)
{
	int result;

	result = strcmp(stream_name(left.stream), stream_name(right.stream));
	if (result != 0)
		return (result);
	if (left.line != right.line)
		return (left.line < right.line ? -1 : 1);
	if (left.pos != right.pos)
		return (left.pos < right.pos ? -1 : 1);
	return (0);
}

static int
compare_lock_transition_finding(const void *left_arg, const void *right_arg)
{
	const struct lock_transition_finding *left = left_arg;
	const struct lock_transition_finding *right = right_arg;
	const struct instruction *left_origin = left->call_instruction != NULL ?
	    left->call_instruction : left->transition_instruction;
	const struct instruction *right_origin =
	    right->call_instruction != NULL ?
	    right->call_instruction : right->transition_instruction;
	struct position left_pos = left_origin->call_expr != NULL ?
	    left_origin->call_expr->pos : left_origin->pos;
	struct position right_pos = right_origin->call_expr != NULL ?
	    right_origin->call_expr->pos : right_origin->pos;
	int result;

	result = compare_transition_position(left_pos, right_pos);
	if (result != 0)
		return (result);
	left_pos = left->transition_instruction->call_expr != NULL ?
	    left->transition_instruction->call_expr->pos :
	    left->transition_instruction->pos;
	right_pos = right->transition_instruction->call_expr != NULL ?
	    right->transition_instruction->call_expr->pos :
	    right->transition_instruction->pos;
	result = compare_transition_position(left_pos, right_pos);
	if (result != 0)
		return (result);
	if (left->action < right->action)
		return (-1);
	if (left->action > right->action)
		return (1);
	return (AVL_PCMP(left->transition_instruction,
	    right->transition_instruction));
}

static void
record_lock_transition_finding(avl_tree_t *findings,
    const struct lock_transition_observation *observation,
    struct function_context *caller_context,
    struct function_context *callee_context,
    struct instruction *call_instruction)
{
	struct lock_transition_finding key = {
		.callee_function = callee_context != NULL ?
		    callee_context->function : NULL,
		.call_instruction = call_instruction,
		.transition_instruction = observation->instruction,
		.action = observation->action
	};
	struct lock_transition_finding *finding;
	avl_index_t where;

	(void) caller_context;
	finding = avl_find(findings, &key, &where);
	if (finding == NULL) {
		finding = calloc(1, sizeof (*finding));
		if (finding == NULL)
			die("cannot allocate lock transition finding");
		*finding = key;
		finding->access = observation->access;
		avl_insert(findings, finding, where);
	}
	finding->valid += observation->valid;
	finding->uncertain += observation->uncertain;
	finding->invalid += observation->invalid;
}

struct lock_transition_trace {
	avl_tree_t *findings;
	const struct lock_transition_observation *observation;
};

static void
record_lock_transition_root(struct function_context *caller_context,
    struct function_context *callee_context,
    struct instruction *call_instruction, void *data_arg)
{
	struct lock_transition_trace *data = data_arg;

	record_lock_transition_finding(data->findings, data->observation,
	    caller_context, callee_context, call_instruction);
}

static void
trace_lock_transition(avl_tree_t *findings,
    const struct lock_transition_observation *observation)
{
	struct lock_transition_trace data = {
		.findings = findings,
		.observation = observation
	};

	if (observation->context->kind == FUNCTION_CONTEXT_ROOT ||
	    (observation->action != LOCKLINT_LOCK_ACQUIRE &&
	    observation->action != LOCKLINT_LOCK_RESULT_ACQUIRE &&
	    observation->action != LOCKLINT_LOCK_RELEASE &&
	    observation->action != LOCKLINT_LOCK_TRY_UPGRADE &&
	    observation->action != LOCKLINT_LOCK_DOWNGRADE)) {
		record_lock_transition_finding(findings, observation, NULL, NULL,
		    NULL);
		return;
	}
	(void) for_each_root_call(observation->context,
	    record_lock_transition_root, &data);
}

/*
 * Classify one instruction after all exact states reaching it are known.
 */
static struct point_state *
observe_lock_transition(struct analysis *analysis, avl_tree_t *findings,
    struct function_context *context, struct point_state *first)
{
	struct instruction *insn = first->point.next_instruction;
	struct lock_transition_observation observation = {
		.context = context,
		.instruction = insn
	};
	struct locklint_access access;
	struct lock_identity *identity;
	struct point_state *point_state;
	enum locklint_lock_action action;
	enum locklint_lock_mode mode;
	bool composed;
	bool existed;
	int error;

	action = locklint_get_lock_action(context->function->tu, insn, &access,
	    &mode);
	observation.action = action;
	observation.access = access;
	for (point_state = first; point_state != NULL &&
	    same_analysis_point(first, point_state);
	    point_state = AVL_NEXT(&context->point_states, point_state)) {
		unsigned int current_modes;

		if ((action != LOCKLINT_LOCK_ACQUIRE &&
		    action != LOCKLINT_LOCK_RESULT_ACQUIRE &&
		    action != LOCKLINT_LOCK_RELEASE &&
		    action != LOCKLINT_LOCK_WAIT &&
		    action != LOCKLINT_LOCK_DOWNGRADE &&
		    action != LOCKLINT_LOCK_TRY_UPGRADE) ||
		    access.root == NULL)
			continue;
		error = context_access_identity(analysis, context,
		    point_state->state, &access, &identity, &existed,
		    &composed);
		if (error != 0)
			die("cannot identify lock diagnostic: %s",
			    strerror(error));
		if (!existed)
			die("lock diagnostic identity was not observed");
		current_modes = context_state_lock_modes(point_state->state,
		    identity);
		if (action == LOCKLINT_LOCK_DOWNGRADE &&
		    current_modes == LOCKLINT_MODE_WRITER) {
			observation.valid++;
		} else if (action == LOCKLINT_LOCK_DOWNGRADE &&
		    (current_modes & LOCKLINT_MODE_WRITER) != 0) {
			observation.uncertain++;
		} else if (action == LOCKLINT_LOCK_TRY_UPGRADE &&
		    current_modes == LOCKLINT_MODE_READER) {
			observation.valid++;
		} else if (action == LOCKLINT_LOCK_TRY_UPGRADE &&
		    (current_modes & LOCKLINT_MODE_READER) != 0) {
			observation.uncertain++;
		} else if (action == LOCKLINT_LOCK_WAIT &&
		    current_modes == LOCKLINT_MODE_MUTEX) {
			observation.valid++;
		} else if (action == LOCKLINT_LOCK_WAIT &&
		    (current_modes & LOCKLINT_MODE_MUTEX) != 0) {
			observation.uncertain++;
		} else if (((action == LOCKLINT_LOCK_ACQUIRE ||
		    action == LOCKLINT_LOCK_RESULT_ACQUIRE) &&
		    current_modes != 0) ||
		    (action == LOCKLINT_LOCK_RELEASE && current_modes == 0) ||
		    action == LOCKLINT_LOCK_WAIT ||
		    action == LOCKLINT_LOCK_DOWNGRADE ||
		    action == LOCKLINT_LOCK_TRY_UPGRADE) {
			observation.invalid++;
		} else {
			observation.valid++;
		}
	}
	if (observation.invalid != 0 || observation.uncertain != 0)
		trace_lock_transition(findings, &observation);
	return (point_state);
}

static void
report_lock_transition(struct lock_transition_finding *finding)
{
	bool definite = finding->valid == 0 && finding->uncertain == 0;
	struct instruction *instruction = finding->call_instruction != NULL ?
	    finding->call_instruction : finding->transition_instruction;
	struct position pos = instruction->call_expr != NULL ?
	    instruction->call_expr->pos : instruction->pos;
	const char *callee_name = finding->callee_function != NULL ?
	    function_name(finding->callee_function) : "<unknown>";
	char *name = locklint_access_name(&finding->access);

	if (finding->call_instruction == NULL) {
		if (finding->action == LOCKLINT_LOCK_TRY_UPGRADE) {
			locklint_warning(definite ?
			    LOCKLINT_DIAG_LOCK_NOT_READ_HELD :
			    LOCKLINT_DIAG_LOCK_MAYBE_NOT_READ_HELD, pos,
			    definite ? "lock '%s' is not read-held" :
			    "lock '%s' may not be read-held", name);
		} else if (finding->action == LOCKLINT_LOCK_DOWNGRADE) {
			locklint_warning(definite ?
			    LOCKLINT_DIAG_LOCK_NOT_WRITE_HELD :
			    LOCKLINT_DIAG_LOCK_MAYBE_NOT_WRITE_HELD, pos,
			    definite ? "lock '%s' is not write-held" :
			    "lock '%s' may not be write-held", name);
		} else if (finding->action == LOCKLINT_LOCK_ACQUIRE ||
		    finding->action == LOCKLINT_LOCK_RESULT_ACQUIRE) {
			locklint_warning(definite ?
			    LOCKLINT_DIAG_LOCK_ALREADY_HELD :
			    LOCKLINT_DIAG_LOCK_MAYBE_ALREADY_HELD, pos,
			    definite ? "lock '%s' is already held" :
			    "lock '%s' may already be held", name);
		} else {
			locklint_warning(definite ? LOCKLINT_DIAG_LOCK_NOT_HELD :
			    LOCKLINT_DIAG_LOCK_MAYBE_NOT_HELD, pos,
			    definite ? "lock '%s' is not held" :
			    "lock '%s' may not be held", name);
		}
		free(name);
		return;
	}
	if (finding->action == LOCKLINT_LOCK_TRY_UPGRADE) {
		locklint_warning(definite ? LOCKLINT_DIAG_LOCK_NOT_READ_HELD :
		    LOCKLINT_DIAG_LOCK_MAYBE_NOT_READ_HELD, pos,
		    (definite ? "call to '%s' upgrades lock '%s' that is "
		    "not read-held" : "call to '%s' may upgrade lock '%s' "
		    "that is not read-held"),
		    callee_name, name);
	} else if (finding->action == LOCKLINT_LOCK_DOWNGRADE) {
		locklint_warning(definite ? LOCKLINT_DIAG_LOCK_NOT_WRITE_HELD :
		    LOCKLINT_DIAG_LOCK_MAYBE_NOT_WRITE_HELD, pos,
		    (definite ? "call to '%s' downgrades lock '%s' that is "
		    "not write-held" : "call to '%s' may downgrade lock '%s' "
		    "that is not write-held"),
		    callee_name, name);
	} else if (finding->action == LOCKLINT_LOCK_ACQUIRE ||
	    finding->action == LOCKLINT_LOCK_RESULT_ACQUIRE) {
		locklint_warning(definite ? LOCKLINT_DIAG_LOCK_ALREADY_HELD :
		    LOCKLINT_DIAG_LOCK_MAYBE_ALREADY_HELD, pos,
		    (definite ? "call to '%s' acquires already-held lock '%s'" :
		    "call to '%s' may acquire already-held lock '%s'"),
		    callee_name, name);
	} else if (finding->action == LOCKLINT_LOCK_WAIT) {
		locklint_warning(definite ? LOCKLINT_DIAG_LOCK_NOT_HELD :
		    LOCKLINT_DIAG_LOCK_MAYBE_NOT_HELD, pos,
		    definite ? "call to '%s' waits on lock '%s' that is "
		    "not held" : "call to '%s' may wait on lock '%s' that "
		    "is not held", callee_name, name);
	} else {
		locklint_warning(definite ? LOCKLINT_DIAG_LOCK_NOT_HELD :
		    LOCKLINT_DIAG_LOCK_MAYBE_NOT_HELD, pos,
		    definite ? "call to '%s' releases lock '%s' that is "
		    "not held" : "call to '%s' may release lock '%s' that "
		    "is not held", callee_name, name);
	}
	{
		struct position source =
		    finding->transition_instruction->call_expr != NULL ?
		    finding->transition_instruction->call_expr->pos :
		    finding->transition_instruction->pos;

		locklint_info(source, "invalid lock transition is here");
	}
	free(name);
}

static void
diagnose_lock_transitions(struct analysis *analysis)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	struct lock_transition_finding *finding;
	avl_tree_t findings;
	int error;

	avl_create(&findings, compare_lock_transition_finding,
	    sizeof (struct lock_transition_finding),
	    offsetof(struct lock_transition_finding, by_origin));
	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct function_context *context;

		statistics.lock_transition_contexts_enum++;
		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context)) {
			struct point_state *point_state;

			statistics.lock_transition_point_states_enum++;
			point_state = avl_first(&context->point_states);
			if (!context_has_analysis_root(context))
				continue;
			while (point_state != NULL) {
				if (point_state->point.next_instruction == NULL) {
					point_state = AVL_NEXT(
					    &context->point_states, point_state);
					continue;
				}
				point_state = observe_lock_transition(analysis,
				    &findings, context, point_state);
			}
		}
	}
	callgraph_iter_close(iterator);
	for (finding = avl_first(&findings); finding != NULL;
	    finding = AVL_NEXT(&findings, finding)) {
		struct lock_transition_finding direct = {
			.call_instruction = NULL,
			.transition_instruction = finding->transition_instruction,
			.action = finding->action
		};

		/*
		 * A direct root finding already identifies an internally
		 * reachable duplicate acquisition.  Caller-attributed copies
		 * add no state information; retain them only when the invalid
		 * acquisition depends on a caller's incoming state.
		 */
		if ((finding->action == LOCKLINT_LOCK_ACQUIRE ||
		    finding->action == LOCKLINT_LOCK_RESULT_ACQUIRE) &&
		    finding->call_instruction != NULL &&
		    avl_find(&findings, &direct, NULL) != NULL)
			continue;
		report_lock_transition(finding);
	}
	while (!avl_is_empty(&findings)) {
		finding = avl_first(&findings);

		avl_remove(&findings, finding);
		free(finding);
	}
	avl_destroy(&findings);
}

struct declared_order_observation_violation {
	const struct locklint_order_violation *violation;
	const struct point_state *last_point_state;
	size_t states;
	struct declared_order_observation_violation *next;
};

struct observed_held_identity {
	const struct lock_identity *identity;
	const struct point_state *last_point_state;
	size_t states;
	struct observed_held_identity *next;
};

struct declared_order_observation {
	struct function_context *context;
	const struct instruction *acquisition_instruction;
	size_t states;
	bool condition_wait;
	struct declared_order_observation_violation *violations;
	struct observed_held_identity *held_identities;
	avl_node_t by_context;
};

static int
compare_declared_order_observation(const void *left_arg,
    const void *right_arg)
{
	const struct declared_order_observation *left = left_arg;
	const struct declared_order_observation *right = right_arg;
	int result;

	result = AVL_PCMP(left->context, right->context);
	if (result != 0)
		return (result);
	return (AVL_PCMP(left->acquisition_instruction,
	    right->acquisition_instruction));
}

struct declared_order_origin {
	struct function_info *callee_function;
	struct instruction *call_instruction;
	const struct instruction *acquisition_instruction;
	size_t states;
	avl_node_t by_source;
};

enum wait_exemption_problem {
	WAIT_EXEMPT_ON_ACTIVE,
	WAIT_EXEMPT_OFF_INACTIVE,
	WAIT_EXEMPT_RELEASE_ACTIVE,
	WAIT_EXEMPT_RETURN_CHANGED
};

struct wait_exemption_finding {
	struct instruction *instruction;
	enum wait_exemption_problem problem;
	size_t states;
	size_t invalid;
	avl_node_t by_key;
};

static int
compare_wait_exemption_finding(const void *left_arg, const void *right_arg)
{
	const struct wait_exemption_finding *left = left_arg;
	const struct wait_exemption_finding *right = right_arg;
	int order = AVL_PCMP(left->instruction, right->instruction);

	if (order != 0)
		return (order);
	if (left->problem < right->problem)
		return (-1);
	if (left->problem > right->problem)
		return (1);
	return (0);
}

static void
record_wait_exemption_finding(avl_tree_t *findings,
    struct instruction *instruction,
    enum wait_exemption_problem problem, bool invalid)
{
	struct wait_exemption_finding key = {
		.instruction = instruction,
		.problem = problem
	};
	struct wait_exemption_finding *finding;
	avl_index_t where;

	finding = avl_find(findings, &key, &where);
	if (finding == NULL) {
		finding = calloc(1, sizeof (*finding));
		if (finding == NULL)
			die("cannot allocate wait exemption finding");
		finding->instruction = instruction;
		finding->problem = problem;
		avl_insert(findings, finding, where);
	}
	finding->states++;
	if (invalid)
		finding->invalid++;
}

/*
 * Validate scoped wait-exemption transitions after the fixed point so one
 * source annotation produces one definite or possible diagnostic.
 */
static void
diagnose_wait_exemptions(struct analysis *analysis)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	avl_tree_t findings;
	int error;

	avl_create(&findings, compare_wait_exemption_finding,
	    sizeof (struct wait_exemption_finding),
	    offsetof(struct wait_exemption_finding, by_key));
	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct function_context *context;

		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context)) {
			struct point_state *point_state;

			/*
			 * Effect-only contexts intentionally use synthetic
			 * entry lock states to summarize operation contracts.
			 * They do not represent executable roots and must not
			 * make source wait-exemption transitions look invalid.
			 */
			if (context->kind == FUNCTION_CONTEXT_EFFECT_CALLER ||
			    context->kind == FUNCTION_CONTEXT_EFFECT_CONTRACT)
				continue;
			for (point_state = avl_first(&context->point_states);
			    point_state != NULL; point_state = AVL_NEXT(
			    &context->point_states, point_state)) {
				struct instruction *instruction =
				    point_state->point.next_instruction;
				struct locklint_access access;
				struct lock_identity *identity;
				enum locklint_lock_action action;
				enum locklint_lock_mode mode;
				unsigned int flags;
				bool held;
				bool composed;
				bool enable;
				bool existed;
				int identity_error;

				if (instruction == NULL)
					continue;
				if (locklint_get_wait_exemption(function->tu,
				    instruction, &enable, &access) &&
				    access.root != NULL) {
					identity_error = context_access_identity(
					    analysis, context, point_state->state,
					    &access, &identity, &existed,
					    &composed);
					if (identity_error != 0)
						die("cannot identify wait exemption "
						    "diagnostic: %s",
						    strerror(identity_error));
					flags = context_state_lock_flags(
					    point_state->state, identity);
					held = context_state_lock_modes(
					    point_state->state, identity) != 0;
					if (enable) {
						record_wait_exemption_finding(
						    &findings, instruction,
						    WAIT_EXEMPT_ON_ACTIVE,
						    (flags &
						    SEMANTIC_LOCK_HELD_DURING_WAIT_EXEMPT)
						    != 0);
					} else {
						record_wait_exemption_finding(
						    &findings, instruction,
						    WAIT_EXEMPT_OFF_INACTIVE,
						    held &&
						    (flags &
						    SEMANTIC_LOCK_HELD_DURING_WAIT_EXEMPT)
						    == 0);
					}
					continue;
				}
				action = locklint_get_lock_action(function->tu,
				    instruction, &access, &mode);
				if (action == LOCKLINT_LOCK_RELEASE &&
				    access.root != NULL) {
					identity_error = context_access_identity(
					    analysis, context, point_state->state,
					    &access, &identity, &existed,
					    &composed);
					if (identity_error != 0)
						die("cannot identify released wait "
						    "exemption: %s",
						    strerror(identity_error));
					record_wait_exemption_finding(&findings,
					    instruction,
					    WAIT_EXEMPT_RELEASE_ACTIVE,
					    (context_state_lock_flags(
					    point_state->state, identity) &
					    SEMANTIC_LOCK_HELD_DURING_WAIT_EXEMPT)
					    != 0);
					continue;
				}
				if (instruction->opcode == OP_RET) {
					bool changed = false;
					size_t index;

					for (index = 0; index <
					    point_state->state->locks->count;
					    index++) {
						const struct
						    semantic_lock_state *entry =
						    &point_state->state->locks->
						    entries[index];

						if (entry->flags !=
						    context_state_lock_flags(
						    context->entry_state,
						    entry->lock)) {
							changed = true;
							break;
						}
					}
					record_wait_exemption_finding(&findings,
					    instruction,
					    WAIT_EXEMPT_RETURN_CHANGED, changed);
				}
			}
		}
	}
	callgraph_iter_close(iterator);
	while (!avl_is_empty(&findings)) {
		struct wait_exemption_finding *finding =
		    avl_first(&findings);
		struct position pos = finding->instruction->pos;
		bool possible = finding->invalid < finding->states;

		if (finding->invalid != 0) {
			switch (finding->problem) {
			case WAIT_EXEMPT_ON_ACTIVE:
				locklint_warning(
				    LOCKLINT_DIAG_INVALID_WAIT_EXEMPTION, pos,
				    possible ? "wait exemption may already be "
				    "active" : "wait exemption is already "
				    "active");
				break;
			case WAIT_EXEMPT_OFF_INACTIVE:
				locklint_warning(
				    LOCKLINT_DIAG_INVALID_WAIT_EXEMPTION, pos,
				    possible ? "wait exemption may not be "
				    "active" : "wait exemption is not active");
				break;
			case WAIT_EXEMPT_RELEASE_ACTIVE:
				locklint_warning(
				    LOCKLINT_DIAG_INVALID_WAIT_EXEMPTION, pos,
				    possible ? "lock may be released with a "
				    "wait exemption active" : "lock released "
				    "with a wait exemption active");
				break;
			case WAIT_EXEMPT_RETURN_CHANGED:
				locklint_warning(
				    LOCKLINT_DIAG_INVALID_WAIT_EXEMPTION, pos,
				    possible ? "function may return with "
				    "changed wait exemptions" : "function "
				    "returns with changed wait exemptions");
				break;
			}
		}
		avl_remove(&findings, finding);
		free(finding);
	}
	avl_destroy(&findings);
}

static int
compare_declared_order_origin(const void *left_arg, const void *right_arg)
{
	const struct declared_order_origin *left = left_arg;
	const struct declared_order_origin *right = right_arg;
	const struct instruction *left_source =
	    left->call_instruction != NULL ? left->call_instruction :
	    left->acquisition_instruction;
	const struct instruction *right_source =
	    right->call_instruction != NULL ? right->call_instruction :
	    right->acquisition_instruction;
	int result;

	result = AVL_PCMP(left_source, right_source);
	if (result != 0)
		return (result);
	return (AVL_PCMP(left->acquisition_instruction,
	    right->acquisition_instruction));
}

struct declared_order_finding {
	struct declared_order_origin *origin;
	const struct locklint_order_violation *violation;
	size_t states;
	avl_node_t by_key;
};

struct wait_site {
	const struct instruction *instruction;
	size_t states;
	avl_node_t by_instruction;
};

struct wait_lock_finding {
	struct wait_site *site;
	const struct lock_identity *held;
	size_t states;
	struct function_info *callee_function;
	struct instruction *call_instruction;
	avl_node_t by_key;
};

struct condition_wait_mutex_use {
	const struct lock_identity *mutex;
	struct locklint_access condition;
	struct locklint_access mutex_access;
	const struct instruction *instruction;
	avl_node_t by_mutex;
};

struct condition_wait_pairing {
	struct lock_identity_key condition;
	avl_tree_t mutexes;
	size_t mutex_count;
	avl_node_t by_condition;
};

struct condition_wait_pairing_finding {
	const struct condition_wait_mutex_use *first;
	const struct condition_wait_mutex_use *conflict;
};

static int
compare_declared_order_finding(const void *left_arg, const void *right_arg)
{
	const struct declared_order_finding *left = left_arg;
	const struct declared_order_finding *right = right_arg;
	int result;

	result = compare_declared_order_origin(left->origin, right->origin);
	if (result != 0)
		return (result);
	return (AVL_PCMP(left->violation, right->violation));
}

static int
compare_wait_lock_finding(const void *left_arg, const void *right_arg)
{
	const struct wait_lock_finding *left = left_arg;
	const struct wait_lock_finding *right = right_arg;
	struct position left_pos =
	    left->site->instruction->call_expr != NULL ?
	    left->site->instruction->call_expr->pos :
	    left->site->instruction->pos;
	struct position right_pos =
	    right->site->instruction->call_expr != NULL ?
	    right->site->instruction->call_expr->pos :
	    right->site->instruction->pos;
	int result;

	result = compare_transition_position(left_pos, right_pos);
	if (result != 0)
		return (result);
	result = strcmp(locklint_order_identity_name(left->held),
	    locklint_order_identity_name(right->held));
	if (result != 0)
		return (AVL_ISIGN(result));
	return (AVL_PCMP(left->held, right->held));
}

static int
compare_wait_site(const void *left_arg, const void *right_arg)
{
	const struct wait_site *left = left_arg;
	const struct wait_site *right = right_arg;

	return (AVL_PCMP(left->instruction, right->instruction));
}

static int
compare_condition_wait_pairing(const void *left_arg, const void *right_arg)
{
	const struct condition_wait_pairing *left = left_arg;
	const struct condition_wait_pairing *right = right_arg;
	int result;

	result = AVL_PCMP(left->condition.analysis_object,
	    right->condition.analysis_object);
	if (result != 0)
		return (result);
	return (AVL_CMP(left->condition.target_offset,
	    right->condition.target_offset));
}

static int
compare_condition_wait_mutex_use(const void *left_arg, const void *right_arg)
{
	const struct condition_wait_mutex_use *left = left_arg;
	const struct condition_wait_mutex_use *right = right_arg;

	return (AVL_PCMP(left->mutex, right->mutex));
}

static int
compare_condition_wait_pairing_finding(const void *left_arg,
    const void *right_arg)
{
	const struct condition_wait_pairing_finding *left = left_arg;
	const struct condition_wait_pairing_finding *right = right_arg;
	struct position left_pos = left->conflict->instruction->call_expr != NULL ?
	    left->conflict->instruction->call_expr->pos :
	    left->conflict->instruction->pos;
	struct position right_pos =
	    right->conflict->instruction->call_expr != NULL ?
	    right->conflict->instruction->call_expr->pos :
	    right->conflict->instruction->pos;
	int result;

	result = compare_transition_position(left_pos, right_pos);
	if (result != 0)
		return (result);
	left_pos = left->first->instruction->call_expr != NULL ?
	    left->first->instruction->call_expr->pos :
	    left->first->instruction->pos;
	right_pos = right->first->instruction->call_expr != NULL ?
	    right->first->instruction->call_expr->pos :
	    right->first->instruction->pos;
	result = compare_transition_position(left_pos, right_pos);
	if (result != 0)
		return (result);
	result = AVL_PCMP(left->conflict->mutex, right->conflict->mutex);
	if (result != 0)
		return (result);
	return (AVL_PCMP(left->first->mutex, right->first->mutex));
}

/*
 * Visit every synthetic-root call which can reach one concrete context.
 * The provenance module owns graph traversal and duplicate suppression.
 */
static bool
for_each_root_call(struct function_context *context,
    provenance_root_call_f callback, void *data)
{
	bool found;
	int error;

	error = provenance_for_each_root_call(context, callback, data, &found);
	if (error != 0)
		die("cannot traverse context provenance: %s", strerror(error));
	return (found);
}

static void
ignore_root_call(struct function_context *context,
    struct function_context *callee_context, struct instruction *instruction,
    void *data)
{
	(void) context;
	(void) callee_context;
	(void) instruction;
	(void) data;
}

static bool
context_has_analysis_root(struct function_context *context)
{
	if (context->kind == FUNCTION_CONTEXT_ROOT)
		return (true);
	if (context->kind == FUNCTION_CONTEXT_EFFECT_CALLER ||
	    context->kind == FUNCTION_CONTEXT_EFFECT_CONTRACT)
		return (false);
	return (for_each_root_call(context, ignore_root_call, NULL));
}

static void
record_declared_order_origin(avl_tree_t *origins, avl_tree_t *findings,
    const struct declared_order_observation *observation,
    struct function_context *caller_context,
    struct function_context *callee_context,
    struct instruction *call_instruction)
{
	struct declared_order_origin key = {
		.callee_function = callee_context != NULL ?
		    callee_context->function : NULL,
		.call_instruction = call_instruction,
		.acquisition_instruction = observation->acquisition_instruction
	};
	struct declared_order_origin *origin;
	struct declared_order_observation_violation *observed;
	avl_index_t where;

	(void) caller_context;
	origin = avl_find(origins, &key, &where);
	if (origin == NULL) {
		origin = calloc(1, sizeof (*origin));
		if (origin == NULL)
			die("cannot allocate declared order origin");
		*origin = key;
		avl_insert(origins, origin, where);
	}
	origin->states += observation->states;
	for (observed = observation->violations; observed != NULL;
	    observed = observed->next) {
		struct declared_order_finding finding_key = {
			.origin = origin,
			.violation = observed->violation
		};
		struct declared_order_finding *finding;

		finding = avl_find(findings, &finding_key, &where);
		if (finding == NULL) {
			finding = calloc(1, sizeof (*finding));
			if (finding == NULL)
				die("cannot allocate declared order finding");
			finding->origin = origin;
			finding->violation = observed->violation;
			avl_insert(findings, finding, where);
		}
		finding->states += observed->states;
	}
}

struct declared_order_trace {
	avl_tree_t *origins;
	avl_tree_t *findings;
	const struct declared_order_observation *observation;
};

static void
record_declared_order_root(struct function_context *caller_context,
    struct function_context *callee_context,
    struct instruction *call_instruction, void *data_arg)
{
	struct declared_order_trace *data = data_arg;

	record_declared_order_origin(data->origins, data->findings,
	    data->observation, caller_context, callee_context, call_instruction);
}

/*
 * Attribute one context-local acquisition observation to every root call
 * which can reach that exact context.  The visited set bounds recursion.
 */
static void
trace_declared_order_observation(avl_tree_t *origins, avl_tree_t *findings,
    const struct declared_order_observation *observation)
{
	struct declared_order_trace data = {
		.origins = origins,
		.findings = findings,
		.observation = observation
	};

	if (observation->context->kind == FUNCTION_CONTEXT_ROOT) {
		record_declared_order_origin(origins, findings, observation,
		    NULL, NULL, NULL);
		return;
	}
	if (!for_each_root_call(observation->context,
	    record_declared_order_root, &data)) {
		record_declared_order_origin(origins, findings, observation,
		    NULL, NULL, NULL);
	}
}

struct wait_root_trace {
	struct wait_lock_finding *finding;
};

static void
record_wait_root(struct function_context *caller_context,
    struct function_context *callee_context,
    struct instruction *call_instruction, void *data_arg)
{
	struct wait_root_trace *data = data_arg;
	struct wait_lock_finding *finding = data->finding;
	struct position candidate = call_instruction->call_expr != NULL ?
	    call_instruction->call_expr->pos : call_instruction->pos;

	if (finding->call_instruction != NULL) {
		struct position current =
		    finding->call_instruction->call_expr != NULL ?
		    finding->call_instruction->call_expr->pos :
		    finding->call_instruction->pos;

		if (compare_transition_position(candidate, current) >= 0)
			return;
	}
	(void) caller_context;
	finding->callee_function = callee_context->function;
	finding->call_instruction = call_instruction;
}

/*
 * Aggregate wait findings by the underlying wait instruction, not by every
 * root call that reaches it.  Retain one root call only as explanatory
 * provenance for a wrapped wait.
 */
static void
record_wait_observation(avl_tree_t *sites, avl_tree_t *findings,
    const struct declared_order_observation *observation)
{
	struct wait_site site_key = {
		.instruction = observation->acquisition_instruction
	};
	struct wait_site *site;
	struct observed_held_identity *held;
	avl_index_t where;

	if (!observation->condition_wait)
		return;
	site = avl_find(sites, &site_key, &where);
	if (site == NULL) {
		site = calloc(1, sizeof (*site));
		if (site == NULL)
			die("cannot allocate condition wait site");
		*site = site_key;
		avl_insert(sites, site, where);
	}
	site->states += observation->states;
	for (held = observation->held_identities; held != NULL;
	    held = held->next) {
		struct wait_lock_finding finding_key = {
			.site = site,
			.held = held->identity
		};
		struct wait_lock_finding *finding;

		finding = avl_find(findings, &finding_key, &where);
		if (finding == NULL) {
			finding = calloc(1, sizeof (*finding));
			if (finding == NULL)
				die("cannot allocate condition wait finding");
			*finding = finding_key;
			avl_insert(findings, finding, where);
		}
		finding->states += held->states;
		if (observation->context->kind != FUNCTION_CONTEXT_ROOT) {
			struct wait_root_trace data = {
				.finding = finding
			};

			(void) for_each_root_call(observation->context,
			    record_wait_root, &data);
		}
	}
}

/*
 * Retain one source use for each distinct mutex paired with a reached
 * condition variable.  Repeated semantic states and repeated waits using the
 * same pair do not increase the collection.
 */
static void
record_condition_wait_pairing(avl_tree_t *pairings,
    struct lock_identity_key condition_key,
    const struct locklint_access *condition,
    const struct lock_identity *mutex,
    const struct locklint_access *mutex_access,
    const struct instruction *instruction)
{
	struct condition_wait_pairing pairing_key = {
		.condition = condition_key
	};
	struct condition_wait_pairing *pairing;
	struct condition_wait_mutex_use use_key = {
		.mutex = mutex
	};
	struct condition_wait_mutex_use *use;
	struct position candidate = instruction->call_expr != NULL ?
	    instruction->call_expr->pos : instruction->pos;
	avl_index_t where;

	pairing = avl_find(pairings, &pairing_key, &where);
	if (pairing == NULL) {
		pairing = calloc(1, sizeof (*pairing));
		if (pairing == NULL)
			die("cannot allocate condition wait pairing");
		*pairing = pairing_key;
		avl_create(&pairing->mutexes, compare_condition_wait_mutex_use,
		    sizeof (struct condition_wait_mutex_use),
		    offsetof(struct condition_wait_mutex_use, by_mutex));
		avl_insert(pairings, pairing, where);
	}
	use = avl_find(&pairing->mutexes, &use_key, &where);
	if (use == NULL) {
		use = calloc(1, sizeof (*use));
		if (use == NULL)
			die("cannot allocate condition wait mutex use");
		use->mutex = mutex;
		use->condition = *condition;
		use->mutex_access = *mutex_access;
		use->instruction = instruction;
		avl_insert(&pairing->mutexes, use, where);
		pairing->mutex_count++;
		return;
	}
	{
		struct position current = use->instruction->call_expr != NULL ?
		    use->instruction->call_expr->pos : use->instruction->pos;

		if (compare_transition_position(candidate, current) < 0) {
			use->condition = *condition;
			use->mutex_access = *mutex_access;
			use->instruction = instruction;
		}
	}
}

static char *
condition_wait_mutex_name(const struct condition_wait_mutex_use *use)
{
	const char *role = locklint_order_identity_name(use->mutex);
	char *name;

	if (strcmp(role, "<unknown>") == 0)
		return (locklint_access_name(&use->mutex_access));
	name = malloc(strlen(role) + 1);
	if (name == NULL)
		die("cannot allocate condition wait mutex name");
	(void) strcpy(name, role);
	return (name);
}

static void
report_condition_wait_pairings(avl_tree_t *pairings)
{
	struct condition_wait_pairing *pairing;
	struct condition_wait_pairing_finding *findings;
	size_t count = 0;
	size_t index = 0;

	for (pairing = avl_first(pairings); pairing != NULL;
	    pairing = AVL_NEXT(pairings, pairing)) {
		if (pairing->mutex_count > 1)
			count += pairing->mutex_count - 1;
	}
	if (count == 0)
		return;
	findings = calloc(count, sizeof (*findings));
	if (findings == NULL)
		die("cannot allocate condition wait pairing findings");
	for (pairing = avl_first(pairings); pairing != NULL;
	    pairing = AVL_NEXT(pairings, pairing)) {
		struct condition_wait_mutex_use *first = NULL;
		struct condition_wait_mutex_use *use;

		if (pairing->mutex_count < 2)
			continue;
		for (use = avl_first(&pairing->mutexes); use != NULL;
		    use = AVL_NEXT(&pairing->mutexes, use)) {
			struct position use_pos =
			    use->instruction->call_expr != NULL ?
			    use->instruction->call_expr->pos :
			    use->instruction->pos;
			struct position first_pos;

			if (first == NULL) {
				first = use;
				continue;
			}
			first_pos = first->instruction->call_expr != NULL ?
			    first->instruction->call_expr->pos :
			    first->instruction->pos;
			if (compare_transition_position(use_pos, first_pos) < 0)
				first = use;
		}
		for (use = avl_first(&pairing->mutexes); use != NULL;
		    use = AVL_NEXT(&pairing->mutexes, use)) {
			if (use == first)
				continue;
			findings[index++] =
			    (struct condition_wait_pairing_finding) {
				.first = first,
				.conflict = use
			    };
		}
	}
	if (index != count)
		abort();
	qsort(findings, count, sizeof (*findings),
	    compare_condition_wait_pairing_finding);
	for (index = 0; index < count; index++) {
		const struct condition_wait_mutex_use *first =
		    findings[index].first;
		const struct condition_wait_mutex_use *conflict =
		    findings[index].conflict;
		struct position first_pos = first->instruction->call_expr != NULL ?
		    first->instruction->call_expr->pos : first->instruction->pos;
		struct position conflict_pos =
		    conflict->instruction->call_expr != NULL ?
		    conflict->instruction->call_expr->pos :
		    conflict->instruction->pos;
		char *condition_name =
		    locklint_access_name(&conflict->condition);
		char *conflict_mutex_name =
		    condition_wait_mutex_name(conflict);
		char *first_mutex_name =
		    condition_wait_mutex_name(first);

		locklint_warning(LOCKLINT_DIAG_CONDITION_WAIT_MUTEX_MISMATCH,
		    conflict_pos, "condition variable '%s' is used with mutex "
		    "'%s' after use with mutex '%s'", condition_name,
		    conflict_mutex_name, first_mutex_name);
		free(condition_name);
		condition_name = locklint_access_name(&first->condition);
		locklint_info(first_pos, "condition variable '%s' was first "
		    "used with mutex '%s'", condition_name,
		    first_mutex_name);
		free(condition_name);
		free(conflict_mutex_name);
		free(first_mutex_name);
	}
	free(findings);
}

static void
free_condition_wait_pairings(avl_tree_t *pairings)
{
	struct condition_wait_pairing *pairing;

	while ((pairing = avl_first(pairings)) != NULL) {
		struct condition_wait_mutex_use *use;

		while ((use = avl_first(&pairing->mutexes)) != NULL) {
			avl_remove(&pairing->mutexes, use);
			free(use);
		}
		avl_destroy(&pairing->mutexes);
		avl_remove(pairings, pairing);
		free(pairing);
	}
	avl_destroy(pairings);
}

/*
 * Compare each unconditional acquisition with the exact locks held before it.
 * Context-local observations retain safe states as well as inversions before
 * provenance maps them to local acquisition sites or originating root calls.
 */
static void
diagnose_acquisition_order_and_waits(struct analysis *analysis)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	avl_tree_t observations;
	avl_tree_t origins;
	avl_tree_t findings;
	avl_tree_t wait_sites;
	avl_tree_t wait_findings;
	avl_tree_t wait_pairings;
	int error;

	avl_create(&observations, compare_declared_order_observation,
	    sizeof (struct declared_order_observation),
	    offsetof(struct declared_order_observation, by_context));
	avl_create(&origins, compare_declared_order_origin,
	    sizeof (struct declared_order_origin),
	    offsetof(struct declared_order_origin, by_source));
	avl_create(&findings, compare_declared_order_finding,
	    sizeof (struct declared_order_finding),
	    offsetof(struct declared_order_finding, by_key));
	avl_create(&wait_findings, compare_wait_lock_finding,
	    sizeof (struct wait_lock_finding),
	    offsetof(struct wait_lock_finding, by_key));
	avl_create(&wait_sites, compare_wait_site, sizeof (struct wait_site),
	    offsetof(struct wait_site, by_instruction));
	avl_create(&wait_pairings, compare_condition_wait_pairing,
	    sizeof (struct condition_wait_pairing),
	    offsetof(struct condition_wait_pairing, by_condition));
	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct function_context *context;

		statistics.declared_order_contexts_enum++;
		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context)) {
			struct point_state *point_state;

			if (!context_has_analysis_root(context))
				continue;
			statistics.declared_order_point_states_enum++;
			for (point_state = avl_first(&context->point_states);
			    point_state != NULL; point_state = AVL_NEXT(
			    &context->point_states, point_state)) {
				struct instruction *instruction =
				    point_state->point.next_instruction;
				const struct instruction *acquisition = instruction;
				struct declared_order_observation key;
				struct declared_order_observation *observation;
				struct locklint_access access;
				struct lock_identity *acquired;
				enum locklint_lock_action action;
				enum locklint_lock_mode mode;
				avl_index_t where;
				bool composed;
				bool existed;
				size_t index;

				if (point_state->point.conditional_instruction !=
				    NULL &&
				    !point_state->point.conditional_nonzero) {
					acquisition = point_state->point.
					    conditional_instruction;
					action = locklint_get_lock_action(
					    function->tu, acquisition, &access,
					    &mode);
					if (action !=
					    LOCKLINT_LOCK_RESULT_ACQUIRE ||
					    instruction != next_live_instruction(
					    acquisition->bb, acquisition))
						continue;
				} else {
					if (instruction == NULL)
						continue;
					action = locklint_get_lock_action(
					    function->tu, acquisition, &access,
					    &mode);
					if (action != LOCKLINT_LOCK_ACQUIRE &&
					    action != LOCKLINT_LOCK_WAIT &&
					    (action !=
					    LOCKLINT_LOCK_RESULT_ACQUIRE ||
					    call_result_used(acquisition)))
						continue;
				}
				if (access.root == NULL)
					continue;
				error = context_access_identity(analysis, context,
				    point_state->state, &access, &acquired,
				    &existed, &composed);
				if (error != 0)
					die("cannot identify ordered acquisition: "
					    "%s", strerror(error));
				locklint_order_classify_identity(acquired, &access);
				if (action == LOCKLINT_LOCK_WAIT) {
					struct locklint_access condition = { 0 };
					struct lock_identity_key condition_key;
					enum lock_analysis_object_type
					    condition_type;
					bool condition_composed = false;

					if ((context_state_lock_modes(
					    point_state->state, acquired) &
					    LOCKLINT_MODE_MUTEX) == 0)
						continue;
					if (locklint_get_call_argument_access(
					    function->tu, acquisition, 0,
					    &condition) &&
					    condition.root != NULL) {
						error = context_access_key(context,
						    point_state->state,
						    &condition, &condition_key,
						    &condition_type,
						    &condition_composed);
						if (error != 0)
							die("cannot identify condition "
							    "wait variable: %s",
							    strerror(error));
						record_condition_wait_pairing(
						    &wait_pairings,
						    condition_key, &condition,
						    acquired, &access,
						    acquisition);
					}
				}
				{
					struct position pos =
					    acquisition->call_expr != NULL ?
					    acquisition->call_expr->pos :
					    acquisition->pos;

					locklint_order_record_identity_acquisition(
					    acquired, &access, &pos);
				}
				key = (struct declared_order_observation) {
					.context = context,
					.acquisition_instruction = acquisition
				};
				observation = avl_find(&observations, &key,
				    &where);
				if (observation == NULL) {
					observation = calloc(1,
					    sizeof (*observation));
					if (observation == NULL)
						die("cannot allocate declared order "
						    "observation");
					observation->context = context;
					observation->acquisition_instruction =
					    acquisition;
					observation->condition_wait =
					    action == LOCKLINT_LOCK_WAIT;
					avl_insert(&observations, observation,
					    where);
				}
				observation->states++;
				for (index = 0;
				    index < point_state->state->locks->count;
				    index++) {
					const struct lock_identity *held =
					    point_state->state->locks->
					    entries[index].lock;
					const struct locklint_order_violation
					    *violation;
					struct
					    declared_order_observation_violation
					    *observed;
					struct observed_held_identity
					    *observed_held;

					if (held == acquired)
						continue;
					if (action == LOCKLINT_LOCK_WAIT &&
					    (point_state->state->locks->
					    entries[index].flags &
					    SEMANTIC_LOCK_HELD_DURING_WAIT_EXEMPT)
					    != 0)
						continue;
					for (observed_held =
					    observation->held_identities;
					    observed_held != NULL;
					    observed_held = observed_held->next) {
						if (observed_held->identity == held)
							break;
					}
					if (observed_held == NULL) {
						observed_held = calloc(1,
						    sizeof (*observed_held));
						if (observed_held == NULL)
							die("cannot allocate observed "
							    "held identity");
						observed_held->identity = held;
						observed_held->next =
						    observation->held_identities;
						observation->held_identities =
						    observed_held;
					}
					if (observed_held->last_point_state !=
					    point_state) {
						observed_held->states++;
						observed_held->last_point_state =
						    point_state;
					}
					violation =
					    locklint_order_declared_violation(
					    acquired, held);
					if (violation == NULL)
						continue;
					for (observed =
					    observation->violations;
					    observed != NULL;
					    observed = observed->next) {
						if (observed->violation ==
						    violation)
							break;
					}
					if (observed == NULL) {
						observed = calloc(1,
						    sizeof (*observed));
						if (observed == NULL)
							die("cannot allocate "
							    "declared order "
							    "observation");
						observed->violation = violation;
						observed->next =
						    observation->violations;
						observation->violations =
						    observed;
					}
					if (observed->last_point_state !=
					    point_state) {
						observed->states++;
						observed->last_point_state =
						    point_state;
					}
				}
			}
		}
	}
	callgraph_iter_close(iterator);
	while (!avl_is_empty(&observations)) {
		struct declared_order_observation *observation =
		    avl_first(&observations);
		struct declared_order_observation_violation *observed;
		struct observed_held_identity *observed_held;
		struct position acquisition_pos =
		    observation->acquisition_instruction->call_expr != NULL ?
		    observation->acquisition_instruction->call_expr->pos :
		    observation->acquisition_instruction->pos;

		for (observed_held = observation->held_identities;
		    observed_held != NULL; observed_held = observed_held->next) {
			struct locklint_access access;
			struct lock_identity *acquired;
			enum locklint_lock_action action;
			enum locklint_lock_mode mode;
			bool composed;
			bool existed;

			action = locklint_get_lock_action(
			    observation->context->function->tu,
			    observation->acquisition_instruction, &access,
			    &mode);
			if (action == LOCKLINT_LOCK_NONE)
				die("observed acquisition is not a lock event");
			error = context_access_identity(analysis,
			    observation->context,
			    observation->context->entry_state, &access,
			    &acquired, &existed, &composed);
			if (error != 0)
				die("cannot identify observed acquisition: %s",
				    strerror(error));
			locklint_order_record_observed_identities(
			    observed_held->identity, acquired, &acquisition_pos,
			    observed_held->states < observation->states);
		}

		record_wait_observation(&wait_sites, &wait_findings,
		    observation);
		trace_declared_order_observation(&origins, &findings,
		    observation);
		while ((observed_held = observation->held_identities) != NULL) {
			observation->held_identities = observed_held->next;
			free(observed_held);
		}
		while ((observed = observation->violations) != NULL) {
			observation->violations = observed->next;
			free(observed);
		}
		avl_remove(&observations, observation);
		free(observation);
	}
	avl_destroy(&observations);
	while (!avl_is_empty(&findings)) {
		struct declared_order_finding *finding =
		    avl_first(&findings);
		struct declared_order_origin *origin = finding->origin;
		const struct instruction *source =
		    origin->call_instruction != NULL ?
		    origin->call_instruction : origin->acquisition_instruction;
		struct position pos = source->call_expr != NULL ?
		    source->call_expr->pos : source->pos;

		locklint_order_report_declared_violation(finding->violation,
		    &pos, finding->states < origin->states);
		if (origin->call_instruction != NULL) {
			const struct instruction *acquisition =
			    origin->acquisition_instruction;
			struct position acquisition_pos =
			    acquisition->call_expr != NULL ?
			    acquisition->call_expr->pos : acquisition->pos;

			locklint_info(acquisition_pos, "lock acquisition "
			    "reached through callee '%s'",
			    origin->callee_function != NULL ?
			    function_name(origin->callee_function) :
			    "<unknown>");
		}
		avl_remove(&findings, finding);
		free(finding);
	}
	avl_destroy(&findings);
	while (!avl_is_empty(&wait_findings)) {
		struct wait_lock_finding *finding =
		    avl_first(&wait_findings);
		const struct instruction *wait = finding->site->instruction;
		struct position pos = wait->call_expr != NULL ?
		    wait->call_expr->pos : wait->pos;
		bool possible = finding->states < finding->site->states;

		locklint_warning(possible ?
		    LOCKLINT_DIAG_LOCK_MAYBE_HELD_DURING_WAIT :
		    LOCKLINT_DIAG_LOCK_HELD_DURING_WAIT, pos,
		    possible ? "condition wait may occur while holding "
		    "lock '%s'" : "condition wait occurs while holding "
		    "lock '%s'",
		    locklint_order_identity_name(finding->held));
		if (finding->call_instruction != NULL) {
			struct position call_pos =
			    finding->call_instruction->call_expr != NULL ?
			    finding->call_instruction->call_expr->pos :
			    finding->call_instruction->pos;

			locklint_info(call_pos, "lock is held on a path "
			    "through call to '%s'",
			    finding->callee_function != NULL ?
			    function_name(finding->callee_function) :
			    "<unknown>");
		}
		avl_remove(&wait_findings, finding);
		free(finding);
	}
	avl_destroy(&wait_findings);
	report_condition_wait_pairings(&wait_pairings);
	free_condition_wait_pairings(&wait_pairings);
	while (!avl_is_empty(&wait_sites)) {
		struct wait_site *site = avl_first(&wait_sites);

		avl_remove(&wait_sites, site);
		free(site);
	}
	avl_destroy(&wait_sites);
	while (!avl_is_empty(&origins)) {
		struct declared_order_origin *origin = avl_first(&origins);

		avl_remove(&origins, origin);
		free(origin);
	}
	avl_destroy(&origins);
}

struct lock_assertion_observation {
	struct function_context *context;
	struct instruction *assertion_instruction;
	const struct entry_lock_requirement *entry_requirement;
	struct locklint_access access;
	unsigned int asserted_modes;
	bool valid;
	bool invalid;
	avl_node_t by_context;
};

static int
compare_lock_assertion_observation(const void *left_arg, const void *right_arg)
{
	const struct lock_assertion_observation *left = left_arg;
	const struct lock_assertion_observation *right = right_arg;
	int result;

	result = AVL_PCMP(left->context, right->context);
	if (result != 0)
		return (result);
	return (AVL_PCMP(
	    left->entry_requirement != NULL ?
	    (const void *)left->entry_requirement :
	    (const void *)left->assertion_instruction,
	    right->entry_requirement != NULL ?
	    (const void *)right->entry_requirement :
	    (const void *)right->assertion_instruction));
}

struct lock_assertion_finding {
	struct function_info *callee_function;
	struct instruction *call_instruction;
	struct instruction *assertion_instruction;
	const struct entry_lock_requirement *entry_requirement;
	struct locklint_access access;
	unsigned int asserted_modes;
	bool valid;
	bool invalid;
	avl_node_t by_call;
};

static int
compare_lock_assertion_finding(const void *left_arg, const void *right_arg)
{
	const struct lock_assertion_finding *left = left_arg;
	const struct lock_assertion_finding *right = right_arg;
	int result;

	result = AVL_PCMP(left->call_instruction, right->call_instruction);
	if (result != 0)
		return (result);
	return (AVL_PCMP(
	    left->entry_requirement != NULL ?
	    (const void *)left->entry_requirement :
	    (const void *)left->assertion_instruction,
	    right->entry_requirement != NULL ?
	    (const void *)right->entry_requirement :
	    (const void *)right->assertion_instruction));
}

static const char *
asserted_mode_name(unsigned int modes)
{
	switch (modes) {
	case LOCKLINT_MODE_MUTEX:
		return ("mutex-held");
	case LOCKLINT_MODE_READER:
		return ("read-held");
	case LOCKLINT_MODE_WRITER:
		return ("write-held");
	case LOCKLINT_MODE_READER | LOCKLINT_MODE_WRITER:
		return ("lock-held");
	case LOCKLINT_MODE_UNHELD:
		return ("not-held");
	case LOCKLINT_MODE_UNHELD | LOCKLINT_MODE_READER:
		return ("not-write-held");
	case LOCKLINT_MODE_UNHELD | LOCKLINT_MODE_WRITER:
		return ("not-read-held");
	default:
		return ("lock-state");
	}
}

static void
record_lock_assertion_finding(avl_tree_t *findings,
    const struct lock_assertion_observation *observation,
    struct function_info *callee_function, struct instruction *call_instruction)
{
	struct lock_assertion_finding key = {
		.call_instruction = call_instruction,
		.assertion_instruction = observation->assertion_instruction,
		.entry_requirement = observation->entry_requirement
	};
	struct lock_assertion_finding *finding;
	avl_index_t where;

	finding = avl_find(findings, &key, &where);
	if (finding == NULL) {
		finding = calloc(1, sizeof (*finding));
		if (finding == NULL)
			die("cannot allocate lock assertion finding");
		finding->callee_function = callee_function;
		finding->call_instruction = call_instruction;
		finding->assertion_instruction =
		    observation->assertion_instruction;
		finding->entry_requirement = observation->entry_requirement;
		finding->access = observation->access;
		finding->asserted_modes = observation->asserted_modes;
		avl_insert(findings, finding, where);
	}
	finding->valid |= observation->valid;
	finding->invalid |= observation->invalid;
}

struct lock_assertion_trace {
	avl_tree_t *findings;
	const struct lock_assertion_observation *observation;
};

static void
record_lock_assertion_root(struct function_context *caller_context,
    struct function_context *callee_context,
    struct instruction *call_instruction, void *data_arg)
{
	struct lock_assertion_trace *data = data_arg;

	(void) caller_context;
	record_lock_assertion_finding(data->findings, data->observation,
	    callee_context->function, call_instruction);
}

/*
 * Walk incoming context provenance to the calls made by synthetic roots.
 * Contexts are canonical graph nodes, so a visited set bounds recursive and
 * mutually recursive paths without losing distinct root call sites.
 */
static void
trace_lock_assertion_observation(avl_tree_t *findings,
    const struct lock_assertion_observation *observation)
{
	struct lock_assertion_trace data = {
		.findings = findings,
		.observation = observation
	};

	if (!for_each_root_call(observation->context,
	    record_lock_assertion_root, &data)) {
		record_lock_assertion_finding(findings, observation, NULL, NULL);
	}
}

/*
 * Report assertion failures from concrete caller contexts.  Synthetic roots
 * supply contract assumptions and therefore do not represent failing callers.
 */
static void
diagnose_lock_assertions(struct analysis *analysis)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	avl_tree_t observations;
	avl_tree_t findings;
	int error;

	avl_create(&observations, compare_lock_assertion_observation,
	    sizeof (struct lock_assertion_observation),
	    offsetof(struct lock_assertion_observation, by_context));
	avl_create(&findings, compare_lock_assertion_finding,
	    sizeof (struct lock_assertion_finding),
	    offsetof(struct lock_assertion_finding, by_call));
	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct function_context *context;

		statistics.lock_assertion_contexts_enum++;
		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context)) {
			const struct entry_lock_requirement *requirement;
			struct point_state *point_state;

			if (context->kind != FUNCTION_CONTEXT_CALLER ||
			    !context_has_analysis_root(context))
				continue;
			for (requirement = function->entry_lock_requirements;
			    requirement != NULL;
			    requirement = requirement->next) {
				struct lock_assertion_observation key = {
					.context = context,
					.entry_requirement = requirement
				};
				struct lock_assertion_observation *observation;
				struct lock_identity *identity;
				unsigned int current_modes;
				avl_index_t where;
				bool composed;
				bool existed;

				error = context_identity_intern(analysis, context,
				    context->entry_state, requirement->key,
				    requirement->object_type, &identity, &existed,
				    &composed);
				if (error != 0)
					die("cannot identify command entry "
					    "assertion diagnostic: %s",
					    strerror(error));
				current_modes = context_state_lock_modes(
				    context->entry_state, identity);
				if (current_modes == 0)
					current_modes = LOCKLINT_MODE_UNHELD;
				observation = avl_find(&observations, &key,
				    &where);
				if (observation == NULL) {
					observation = calloc(1,
					    sizeof (*observation));
					if (observation == NULL)
						die("cannot allocate command entry "
						    "assertion observation");
					observation->context = context;
					observation->entry_requirement =
					    requirement;
					observation->asserted_modes =
					    requirement->asserted_modes;
					avl_insert(&observations, observation,
					    where);
				}
				if ((current_modes &
				    requirement->asserted_modes) != 0)
					observation->valid = true;
				else
					observation->invalid = true;
			}
			statistics.lock_assertion_point_states_enum++;
			for (point_state = avl_first(&context->point_states);
			    point_state != NULL; point_state = AVL_NEXT(
			    &context->point_states, point_state)) {
				struct lock_assertion_observation key;
				struct lock_assertion_observation *observation;
				struct locklint_access access;
				struct lock_identity *identity;
				unsigned int asserted_modes;
				unsigned int current_modes;
				avl_index_t where;
				bool composed;
				bool existed;

				if (point_state->point.next_instruction == NULL)
					continue;
				if (!locklint_get_assertion(function->tu,
				    point_state->point.next_instruction, &access,
				    &asserted_modes) || access.root == NULL)
					continue;
				error = context_access_identity(analysis, context,
				    point_state->state, &access, &identity,
				    &existed, &composed);
				if (error != 0)
					die("cannot identify lock assertion "
					    "diagnostic: %s", strerror(error));
				current_modes = context_state_lock_modes(
				    point_state->state, identity);
				if (current_modes == 0)
					current_modes = LOCKLINT_MODE_UNHELD;
				key = (struct lock_assertion_observation) {
					.context = context,
					.assertion_instruction =
					    point_state->point.next_instruction
				};
				observation = avl_find(&observations, &key,
				    &where);
				if (observation == NULL) {
					observation = calloc(1,
					    sizeof (*observation));
					if (observation == NULL)
						die("cannot allocate lock assertion "
						    "observation");
					observation->context = context;
					observation->assertion_instruction =
					    key.assertion_instruction;
					observation->access = access;
					observation->asserted_modes =
					    asserted_modes;
					avl_insert(&observations, observation,
					    where);
				}
				if ((current_modes & asserted_modes) != 0)
					observation->valid = true;
				else
					observation->invalid = true;
			}
		}
	}
	callgraph_iter_close(iterator);
	while (!avl_is_empty(&observations)) {
		struct lock_assertion_observation *observation =
		    avl_first(&observations);

		trace_lock_assertion_observation(&findings, observation);
		avl_remove(&observations, observation);
		free(observation);
	}
	avl_destroy(&observations);
	while (!avl_is_empty(&findings)) {
		struct lock_assertion_finding *finding =
		    avl_first(&findings);
		struct instruction *assertion =
		    finding->assertion_instruction;
		struct position assertion_pos = { .type = TOKEN_BAD };
		char *source_name = NULL;
		const char *name;
		const char *mode = asserted_mode_name(
		    finding->asserted_modes);

		if (assertion != NULL) {
			assertion_pos = assertion->call_expr != NULL ?
			    assertion->call_expr->pos : assertion->pos;
			source_name = locklint_access_name(&finding->access);
			name = source_name;
		} else {
			name = finding->entry_requirement->name;
		}
		if (finding->call_instruction != NULL && finding->invalid) {
			struct instruction *call = finding->call_instruction;
			struct position call_pos = call->call_expr != NULL ?
			    call->call_expr->pos : call->pos;
			const char *callee_name =
			    finding->callee_function != NULL ?
			    function_name(finding->callee_function) :
			    "<unknown>";

			if (finding->valid) {
				locklint_warning(
				    LOCKLINT_DIAG_CONDITIONAL_ASSERTED_LOCK_REQUIREMENT,
				    call_pos, "asserted %s requirement for lock "
				    "'%s' is not established on every path "
				    "calling '%s'", mode, name, callee_name);
			} else {
				locklint_warning(
				    LOCKLINT_DIAG_ASSERTED_LOCK_REQUIREMENT,
				    call_pos, "call to '%s' does not satisfy "
				    "asserted %s requirement for lock '%s'",
				    callee_name, mode, name);
			}
			if (finding->entry_requirement != NULL) {
				locklint_file_info(
				    finding->entry_requirement->command_file,
				    finding->entry_requirement->command_line,
				    "asserted requirement is here");
			} else {
				locklint_info(assertion_pos,
				    "asserted requirement is here");
			}
		} else if (finding->call_instruction == NULL &&
		    finding->invalid) {
			if (finding->entry_requirement != NULL) {
				if (finding->valid) {
					locklint_file_warning(
					    LOCKLINT_DIAG_CONDITIONAL_ASSERTED_LOCK_REQUIREMENT,
					    finding->entry_requirement->command_file,
					    finding->entry_requirement->command_line,
					    "asserted %s requirement for lock '%s' "
					    "is not established on every path",
					    mode, name);
				} else {
					locklint_file_warning(
					    LOCKLINT_DIAG_ASSERTED_LOCK_REQUIREMENT,
					    finding->entry_requirement->command_file,
					    finding->entry_requirement->command_line,
					    "lock '%s' does not satisfy asserted %s "
					    "requirement", name, mode);
				}
			} else if (finding->valid) {
				locklint_warning(
				    LOCKLINT_DIAG_CONDITIONAL_ASSERTED_LOCK_REQUIREMENT,
				    assertion_pos, "asserted %s requirement for "
				    "lock '%s' is not established on every path",
				    mode, name);
			} else {
				locklint_warning(
				    LOCKLINT_DIAG_ASSERTED_LOCK_REQUIREMENT,
				    assertion_pos, "lock '%s' does not satisfy "
				    "asserted %s requirement", name, mode);
			}
		}
		free(source_name);
		avl_remove(&findings, finding);
		free(finding);
	}
	avl_destroy(&findings);
}

struct competition_underflow_finding {
	struct instruction *instruction;
	bool definite;
	bool maybe;
	avl_node_t by_instruction;
};

static int
compare_competition_underflow(const void *left_arg, const void *right_arg)
{
	const struct competition_underflow_finding *left = left_arg;
	const struct competition_underflow_finding *right = right_arg;

	return (AVL_PCMP(left->instruction, right->instruction));
}

static void
diagnose_competition_underflow(void)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct competition_underflow_finding *finding;
		struct function_context *context;
		avl_tree_t findings;

		avl_create(&findings, compare_competition_underflow,
		    sizeof (struct competition_underflow_finding),
		    offsetof(struct competition_underflow_finding,
		    by_instruction));
		statistics.competition_underflow_contexts_enum++;
		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context)) {
			struct point_state *point_state;

			statistics.competition_underflow_point_states_enum++;
			for (point_state = avl_first(&context->point_states);
			    point_state != NULL;
			    point_state = AVL_NEXT(&context->point_states,
			    point_state)) {
				struct competition_interval competition;
				struct competition_underflow_finding key;
				struct instruction *instruction;
				avl_index_t where;

				instruction =
				    point_state->point.next_instruction;
				if (instruction == NULL ||
				    locklint_get_execution_annotation(instruction) !=
				    LOCKLINT_EXECUTION_NO_COMPETITION)
					continue;
				competition =
				    context_state_competition(point_state->state);
				if (competition.entry_condition ||
				    (!competition.minimum_unbounded &&
				    competition.minimum > 0))
					continue;
				key = (struct competition_underflow_finding) {
					.instruction = instruction
				};
				finding = avl_find(&findings, &key, &where);
				if (finding == NULL) {
					finding = calloc(1, sizeof (*finding));
					if (finding == NULL)
						die("cannot allocate competition "
						    "underflow finding");
					finding->instruction = instruction;
					avl_insert(&findings, finding, where);
				}
				if (!competition.maximum_unbounded &&
				    competition.maximum <= 0)
					finding->definite = true;
				else
					finding->maybe = true;
			}
		}
		while ((finding = avl_first(&findings)) != NULL) {
			if (finding->definite) {
				locklint_warning(
				    LOCKLINT_DIAG_COMPETITION_UNDERFLOW,
				    finding->instruction->pos,
				    "competition depth decremented below zero");
			} else if (finding->maybe) {
				locklint_warning(
				    LOCKLINT_DIAG_COMPETITION_MAYBE_UNDERFLOW,
				    finding->instruction->pos,
				    "competition depth may be decremented "
				    "below zero");
			}
			avl_remove(&findings, finding);
			free(finding);
		}
		avl_destroy(&findings);
	}
	callgraph_iter_close(iterator);
}

static bool
same_competition_interval(struct competition_interval left,
    struct competition_interval right)
{
	return (left.minimum == right.minimum &&
	    left.maximum == right.maximum &&
	    left.minimum_unbounded == right.minimum_unbounded &&
	    left.maximum_unbounded == right.maximum_unbounded &&
	    left.entry_condition == right.entry_condition);
}

static void
diagnose_competition_declaration(struct function_info *function,
    struct instruction *instruction, int adjustment)
{
	struct function_context *context;
	bool definite = false;
	bool conditional = false;

	statistics.competition_effect_contexts_enum++;
	for (context = avl_first(&function->contexts.contexts);
	    context != NULL;
	    context = AVL_NEXT(&function->contexts.contexts, context)) {
		struct competition_interval expected;
		struct context_exit *exit;
		size_t valid = 0;
		size_t invalid = 0;
		int error;

		error = context_competition_adjust(
		    context_state_competition(context->entry_state), adjustment,
		    &expected);
		if (error != 0) {
			invalid++;
		} else {
			SLIST_FOREACH(exit, &context->exits, link) {
				if (same_competition_interval(
				    context_state_competition(exit->state),
				    expected))
					valid++;
				else
					invalid++;
			}
			if (SLIST_EMPTY(&context->exits))
				invalid++;
		}
		if (invalid != 0 && valid == 0)
			definite = true;
		else if (invalid != 0)
			conditional = true;
	}
	if (definite) {
		locklint_warning(LOCKLINT_DIAG_DECLARED_COMPETITION_EFFECT,
		    instruction->pos, "function '%s' does not establish "
		    "declared competition-depth %s", function_name(function),
		    adjustment > 0 ? "increase" : "decrease");
	} else if (conditional) {
		locklint_warning(LOCKLINT_DIAG_DECLARED_COMPETITION_EFFECT,
		    instruction->pos, "declared competition-depth %s is not "
		    "established on every return from '%s'",
		    adjustment > 0 ? "increase" : "decrease",
		    function_name(function));
	}
}

static void
diagnose_declared_competition_effects(void)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct basic_block *block;

		FOR_EACH_PTR(function->ep->bbs, block) {
			struct instruction *instruction;

			FOR_EACH_PTR(block->insns, instruction) {
				enum locklint_execution_kind kind;

				if (instruction->bb == NULL)
					continue;
				kind = locklint_get_execution_annotation(
				    instruction);
				if (kind ==
				    LOCKLINT_EXECUTION_COMPETITION_EFFECT) {
					diagnose_competition_declaration(function,
					    instruction, 1);
				} else if (kind ==
				    LOCKLINT_EXECUTION_NO_COMPETITION_EFFECT) {
					diagnose_competition_declaration(function,
					    instruction, -1);
				}
			} END_FOR_EACH_PTR(instruction);
		} END_FOR_EACH_PTR(block);
	}
	callgraph_iter_close(iterator);
}

struct competition_assertion_finding {
	struct instruction *instruction;
	bool definite;
	bool maybe;
	avl_node_t by_instruction;
};

static int
compare_competition_assertion(const void *left_arg, const void *right_arg)
{
	const struct competition_assertion_finding *left = left_arg;
	const struct competition_assertion_finding *right = right_arg;

	return (AVL_PCMP(left->instruction, right->instruction));
}

/*
 * Validate each assertion against every reached competition state without
 * using the assertion to refine state for subsequent instructions.
 */
static void
diagnose_competition_assertions(void)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct competition_assertion_finding *finding;
		struct function_context *context;
		avl_tree_t findings;

		avl_create(&findings, compare_competition_assertion,
		    sizeof (struct competition_assertion_finding),
		    offsetof(struct competition_assertion_finding,
		    by_instruction));
		statistics.competition_assertion_contexts_enum++;
		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context)) {
			struct point_state *point_state;

			statistics.competition_assertion_point_states_enum++;
			for (point_state = avl_first(&context->point_states);
			    point_state != NULL;
			    point_state = AVL_NEXT(&context->point_states,
			    point_state)) {
				struct competition_interval competition;
				struct competition_assertion_finding key;
				struct instruction *instruction;
				avl_index_t where;

				instruction =
				    point_state->point.next_instruction;
				if (instruction == NULL ||
				    locklint_get_execution_annotation(instruction) !=
				    LOCKLINT_EXECUTION_ASSERT_NO_COMPETITION)
					continue;
				competition =
				    context_state_competition(point_state->state);
				if (!competition.maximum_unbounded &&
				    competition.maximum <= 0)
					continue;
				key = (struct competition_assertion_finding) {
					.instruction = instruction
				};
				finding = avl_find(&findings, &key, &where);
				if (finding == NULL) {
					finding = calloc(1, sizeof (*finding));
					if (finding == NULL)
						die("cannot allocate competition "
						    "assertion finding");
					finding->instruction = instruction;
					avl_insert(&findings, finding, where);
				}
				if (!competition.minimum_unbounded &&
				    competition.minimum > 0)
					finding->definite = true;
				else
					finding->maybe = true;
			}
		}
		while ((finding = avl_first(&findings)) != NULL) {
			if (finding->definite) {
				locklint_warning(
				    LOCKLINT_DIAG_ASSERTED_COMPETITION_REQUIREMENT,
				    finding->instruction->pos,
				    "competing threads exist at "
				    "NO_COMPETING_THREADS assertion");
			} else if (finding->maybe) {
				locklint_warning(
				    LOCKLINT_DIAG_CONDITIONAL_ASSERTED_COMPETITION_REQUIREMENT,
				    finding->instruction->pos,
				    "competing threads may exist at "
				    "NO_COMPETING_THREADS assertion");
			}
			avl_remove(&findings, finding);
			free(finding);
		}
		avl_destroy(&findings);
	}
	callgraph_iter_close(iterator);
}

struct no_locks_held_assertion_finding {
	struct instruction *instruction;
	bool may_hold;
	bool may_be_clear;
	avl_node_t by_instruction;
};

static int
compare_no_locks_held_assertion(const void *left_arg, const void *right_arg)
{
	const struct no_locks_held_assertion_finding *left = left_arg;
	const struct no_locks_held_assertion_finding *right = right_arg;

	return (AVL_PCMP(left->instruction, right->instruction));
}

/*
 * Validate the complete reached lock set at each NO_LOCKS_HELD assertion.
 * Findings are aggregated by source assertion rather than by lock identity.
 */
static void
diagnose_no_locks_held_assertions(void)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	avl_tree_t findings;
	int error;

	avl_create(&findings, compare_no_locks_held_assertion,
	    sizeof (struct no_locks_held_assertion_finding),
	    offsetof(struct no_locks_held_assertion_finding, by_instruction));
	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct function_context *context;

		statistics.no_locks_held_assertion_contexts_enum++;
		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context)) {
			struct point_state *point_state;

			statistics.no_locks_held_assertion_point_states_enum++;
			for (point_state = avl_first(&context->point_states);
			    point_state != NULL;
			    point_state = AVL_NEXT(&context->point_states,
			    point_state)) {
				struct no_locks_held_assertion_finding key;
				struct no_locks_held_assertion_finding *finding;
				struct instruction *instruction;
				bool definitely_held = false;
				bool possibly_held = false;
				avl_index_t where;
				size_t index;

				instruction =
				    point_state->point.next_instruction;
				if (instruction == NULL ||
				    locklint_get_execution_annotation(instruction) !=
				    LOCKLINT_EXECUTION_ASSERT_NO_LOCKS_HELD)
					continue;
				for (index = 0;
				    index < point_state->state->locks->count;
				    index++) {
					unsigned int modes =
					    point_state->state->locks->
					    entries[index].modes;
					unsigned int held_modes = modes &
					    (LOCKLINT_MODE_MUTEX |
					    LOCKLINT_MODE_READER |
					    LOCKLINT_MODE_WRITER);

					if (held_modes == 0)
						continue;
					possibly_held = true;
					if ((modes & LOCKLINT_MODE_UNHELD) == 0)
						definitely_held = true;
				}
				key = (struct no_locks_held_assertion_finding) {
					.instruction = instruction
				};
				finding = avl_find(&findings, &key, &where);
				if (finding == NULL) {
					finding = calloc(1, sizeof (*finding));
					if (finding == NULL)
						die("cannot allocate NO_LOCKS_HELD "
						    "assertion finding");
					finding->instruction = instruction;
					avl_insert(&findings, finding, where);
				}
				if (possibly_held)
					finding->may_hold = true;
				if (!definitely_held)
					finding->may_be_clear = true;
			}
		}
	}
	callgraph_iter_close(iterator);
	while (!avl_is_empty(&findings)) {
		struct no_locks_held_assertion_finding *finding =
		    avl_first(&findings);

		if (finding->may_hold && finding->may_be_clear) {
			locklint_warning(
			    LOCKLINT_DIAG_CONDITIONAL_ASSERTED_NO_LOCKS_HELD_REQUIREMENT,
			    finding->instruction->pos,
			    "one or more locks may be held at "
			    "NO_LOCKS_HELD assertion");
		} else if (finding->may_hold) {
			locklint_warning(
			    LOCKLINT_DIAG_ASSERTED_NO_LOCKS_HELD_REQUIREMENT,
			    finding->instruction->pos,
			    "one or more locks are held at "
			    "NO_LOCKS_HELD assertion");
		}
		avl_remove(&findings, finding);
		free(finding);
	}
	avl_destroy(&findings);
}

struct protected_access_diagnostic {
	struct analysis *analysis;
	struct function_context *context;
	struct point_state *first;
	struct instruction *instruction;
	avl_tree_t *findings;
};

struct protected_access_call_witness {
	struct function_info *caller_function;
	struct instruction *call_instruction;
	avl_node_t by_call;
};

struct protected_access_finding {
	struct function_info *function;
	struct instruction *instruction;
	const struct locklint_member_path *path;
	struct locklint_access access;
	struct locklint_access protector;
	enum locklint_protection protection;
	unsigned int required_modes;
	unsigned int observed_modes;
	bool unprotected;
	bool conditional;
	bool read_only_visible;
	bool read_only_maybe_visible;
	size_t states;
	size_t lock_protected;
	size_t role_protected;
	size_t invisible;
	size_t no_competition;
	size_t state_conditional;
	size_t state_unprotected;
	avl_tree_t call_witnesses;
	avl_node_t by_access;
};

static int
compare_protected_access_call_witness(const void *left_arg,
    const void *right_arg)
{
	const struct protected_access_call_witness *left = left_arg;
	const struct protected_access_call_witness *right = right_arg;
	int result;

	result = AVL_PCMP(left->caller_function, right->caller_function);
	if (result != 0)
		return (result);
	return (AVL_PCMP(left->call_instruction, right->call_instruction));
}

static int
compare_protected_access_finding(const void *left_arg, const void *right_arg)
{
	const struct protected_access_finding *left = left_arg;
	const struct protected_access_finding *right = right_arg;
	int order;

	order = AVL_PCMP(left->instruction, right->instruction);
	if (order != 0)
		return (order);
	return (AVL_PCMP(left->path, right->path));
}

static void
record_protected_access_call_witness(struct function_context *caller_context,
    struct function_context *callee_context,
    struct instruction *call_instruction, void *data_arg)
{
	struct protected_access_finding *finding = data_arg;
	struct protected_access_call_witness key = {
		.caller_function = caller_context->function,
		.call_instruction = call_instruction
	};
	struct protected_access_call_witness *witness;
	avl_index_t where;

	(void) callee_context;
	witness = avl_find(&finding->call_witnesses, &key, &where);
	if (witness != NULL)
		return;
	witness = calloc(1, sizeof (*witness));
	if (witness == NULL)
		die("cannot allocate protected access call witness");
	*witness = key;
	avl_insert(&finding->call_witnesses, witness, where);
}

/*
 * Check one policy-bearing leaf against every exact state reaching its
 * instruction.  Rwlock reads accept either held mode, while writes require
 * writer ownership.  Lock protection and read-only status remain independent:
 * holding a lock does not permit modifying read-only data during competition.
 */
static void
diagnose_protected_leaf(const struct locklint_access *access, void *data_arg)
{
	struct protected_access_diagnostic *data = data_arg;
	struct locklint_data_policy policy;
	struct locklint_access protector;
	struct lock_identity *identity;
	struct visibility_region region;
	struct point_state *point_state;
	const struct semantic_alias_set *resolved_aliases = NULL;
	size_t unprotected = 0;
	size_t protected = 0;
	size_t conditional = 0;
	size_t lock_protected = 0;
	size_t role_protected = 0;
	size_t invisible_protected = 0;
	size_t no_competition_protected = 0;
	size_t read_only_visible = 0;
	size_t read_only_hidden = 0;
	size_t read_only_maybe_visible = 0;
	unsigned int required_modes = 0;
	unsigned int observed_modes = 0;
	const struct type_member *protector_role = NULL;
	bool check_lock;
	bool check_read_only;
	bool composed;
	bool existed;
	bool region_available;
	bool resolved = false;
	bool assumed_region = false;
	int error;

	if (!locklint_data_policy(access, &policy, &protector))
		return;
	check_lock = (policy.protection == LOCKLINT_PROTECTION_MUTEX ||
	    policy.protection == LOCKLINT_PROTECTION_RWLOCK ||
	    policy.protection == LOCKLINT_PROTECTION_LOCK_ROLE) &&
	    !policy.read_only &&
	    !(data->instruction->opcode == OP_LOAD &&
	    policy.readable_without_lock);
	if (check_lock) {
		if (policy.lock_role_match)
			protector_role =
			    type_member_lookup_exact(protector.member);
		if (policy.protection == LOCKLINT_PROTECTION_MUTEX)
			required_modes = LOCKLINT_MODE_MUTEX;
		else if (policy.protection == LOCKLINT_PROTECTION_RWLOCK &&
		    data->instruction->opcode == OP_LOAD)
			required_modes =
			    LOCKLINT_MODE_READER | LOCKLINT_MODE_WRITER;
		else if (policy.protection == LOCKLINT_PROTECTION_RWLOCK)
			required_modes = LOCKLINT_MODE_WRITER;
		else if (data->instruction->opcode == OP_LOAD)
			required_modes = LOCKLINT_MODE_MUTEX |
			    LOCKLINT_MODE_READER | LOCKLINT_MODE_WRITER;
		else
			required_modes =
			    LOCKLINT_MODE_MUTEX | LOCKLINT_MODE_WRITER;
	}
	check_read_only = policy.read_only &&
	    data->instruction->opcode == OP_STORE;
	if (!check_lock && !check_read_only)
		return;
	statistics.protected_policy_states_enum++;
	for (point_state = data->first; point_state != NULL &&
	    same_analysis_point(data->first, point_state);
	    point_state = AVL_NEXT(&data->context->point_states, point_state)) {
		struct competition_interval competition =
		    context_state_competition(point_state->state);
		enum semantic_visibility visibility =
		    SEMANTIC_VISIBILITY_VISIBLE;
		bool invisible;

		if (!resolved ||
		    resolved_aliases != point_state->state->aliases) {
			struct assumed_region *assumed;

			resolved = true;
			resolved_aliases = point_state->state->aliases;
			assumed_region = false;
			error = context_access_region(data->context,
			    point_state->state, access, &region,
			    &region_available, &composed);
			if (error != 0)
				die("cannot identify protected access region: %s",
				    strerror(error));
			if (composed)
				data->analysis->counts.
				    binding_identities_composed++;
			if (region_available) {
				for (assumed = data->context->function->
				    assumed_regions; assumed != NULL;
				    assumed = assumed->next) {
					struct visibility_region mapped;

					if (assumed->valid &&
					    map_assumed_region_to_context(
					    data->context, assumed, &mapped) &&
					    region_contains(mapped, region)) {
						assumed_region = true;
						break;
					}
				}
			}
			if (check_lock && policy.protection !=
			    LOCKLINT_PROTECTION_LOCK_ROLE) {
				error = context_access_identity(data->analysis,
				    data->context, point_state->state,
				    &protector, &identity, &existed, &composed);
				if (error != 0)
					die("cannot identify data protector: %s",
					    strerror(error));
				if (composed)
					data->analysis->counts.
					    binding_identities_composed++;
				if (existed)
					data->analysis->counts.
					    lock_identities_reused++;
				else
					data->analysis->counts.
					    lock_identities_created++;
			}
		}
		if (assumed_region)
			continue;
		if (region_available) {
			(void) context_state_effective_visibility(
			    point_state->state, region, &visibility);
		}
		invisible = visibility == SEMANTIC_VISIBILITY_INVISIBLE;

		if (check_lock) {
			unsigned int modes =
			    policy.protection == LOCKLINT_PROTECTION_LOCK_ROLE ?
			    0 : context_state_lock_modes(point_state->state,
			    identity);
			unsigned int role_modes = 0;

			if ((modes & required_modes) == 0 &&
			    protector_role != NULL) {
				statistics.protected_lock_role_queries++;
				role_modes = context_state_lock_role_modes(
				    point_state->state, protector_role);
				observed_modes |= role_modes;
			}

			observed_modes |= modes;
			/*
			 * Dump categories are exclusive.  Prefer the required
			 * lock over the two state-based alternatives so their
			 * counts sum to the number of reaching states.
			 */
			if ((modes & required_modes) != 0) {
				lock_protected++;
				protected++;
			} else if ((role_modes & required_modes) != 0) {
				statistics.protected_lock_role_matches++;
				role_protected++;
				protected++;
			} else if (invisible) {
				invisible_protected++;
				protected++;
			} else if (!competition.maximum_unbounded &&
			    competition.maximum <= 0) {
				no_competition_protected++;
				protected++;
			} else if (competition.entry_condition ||
			    (!competition.minimum_unbounded &&
			    competition.minimum > 0)) {
				unprotected++;
			} else {
				conditional++;
			}
		}
		if (check_read_only) {
			if (invisible ||
			    (!competition.maximum_unbounded &&
			    competition.maximum <= 0)) {
				read_only_hidden++;
			} else if (!competition.minimum_unbounded &&
			    competition.minimum > 0) {
				read_only_visible++;
			} else {
				read_only_maybe_visible++;
			}
		}
	}
	if (unprotected != 0 || conditional != 0 ||
	    read_only_visible != 0 || read_only_maybe_visible != 0 ||
	    (data->analysis->protection_state_stream != NULL && check_lock)) {
		struct protected_access_finding lookup = {
			.instruction = data->instruction,
			.path = access->path
		};
		struct protected_access_finding *finding;
		avl_index_t where;

		finding = avl_find(data->findings, &lookup, &where);
		if (finding == NULL) {
			finding = calloc(1, sizeof (*finding));
			if (finding == NULL)
				die("cannot allocate protected access finding");
			finding->function = data->context->function;
			finding->instruction = data->instruction;
			finding->path = access->path;
			finding->access = *access;
			finding->protector = protector;
			finding->protection = policy.protection;
			finding->required_modes = required_modes;
			avl_create(&finding->call_witnesses,
			    compare_protected_access_call_witness,
			    sizeof (struct protected_access_call_witness),
			    offsetof(struct protected_access_call_witness,
			    by_call));
			avl_insert(data->findings, finding, where);
		}
		finding->observed_modes |= observed_modes;
		finding->states += protected + conditional + unprotected;
		finding->lock_protected += lock_protected;
		finding->role_protected += role_protected;
		finding->invisible += invisible_protected;
		finding->no_competition += no_competition_protected;
		finding->state_conditional += conditional;
		finding->state_unprotected += unprotected;
		if (unprotected != 0 && protected == 0 && conditional == 0) {
			finding->unprotected = true;
			(void) for_each_root_call(data->context,
			    record_protected_access_call_witness, finding);
		} else if (unprotected != 0 || conditional != 0) {
			finding->conditional = true;
			(void) for_each_root_call(data->context,
			    record_protected_access_call_witness, finding);
		}
		if (read_only_visible != 0 && read_only_hidden == 0 &&
		    read_only_maybe_visible == 0)
			finding->read_only_visible = true;
		else if (read_only_visible != 0 ||
		    read_only_maybe_visible != 0)
			finding->read_only_maybe_visible = true;
	}
}

typedef void (*post_fixed_access_f)(struct function_context *,
    struct point_state *, struct instruction *,
    const struct locklint_access *, void *);

struct post_fixed_access_dispatch {
	struct function_context *context;
	struct point_state *first;
	struct instruction *instruction;
	post_fixed_access_f visit;
	void *argument;
};

static void
dispatch_post_fixed_access(const struct locklint_access *access, void *data_arg)
{
	struct post_fixed_access_dispatch *data = data_arg;

	data->visit(data->context, data->first, data->instruction, access,
	    data->argument);
}

/*
 * Visit each analyzed leaf access in one function after fixed-point analysis.
 * Point states for the same static instruction remain grouped; observers can
 * inspect the first state and walk that group without another CFG traversal.
 */
static void
for_each_post_fixed_access(struct function_info *function,
    post_fixed_access_f visit, void *argument)
{
	struct function_context *context;

	for (context = avl_first(&function->contexts.contexts);
	    context != NULL;
	    context = AVL_NEXT(&function->contexts.contexts, context)) {
		struct point_state *first;

		statistics.protected_scan_point_states_enum++;
		first = avl_first(&context->point_states);
		if (!context_has_analysis_root(context))
			continue;
		while (first != NULL) {
			struct instruction *instruction =
			    first->point.next_instruction;
			struct point_state *next;

			if (instruction == NULL) {
				first = AVL_NEXT(&context->point_states, first);
				continue;
			}
			for (next = first; next != NULL &&
			    same_analysis_point(first, next);
			    next = AVL_NEXT(&context->point_states, next))
				;
			if (instruction->opcode == OP_LOAD ||
			    instruction->opcode == OP_STORE) {
				struct post_fixed_access_dispatch data = {
					.context = context,
					.first = first,
					.instruction = instruction,
					.visit = visit,
					.argument = argument
				};

				locklint_for_each_instruction_leaf_access(
				    function->tu, instruction,
				    dispatch_post_fixed_access, &data);
			}
			first = next;
		}
	}
}

struct post_fixed_pass {
	struct analysis *analysis;
	avl_tree_t *findings;
	struct protection_audit_result *audit;
	struct instruction_list *warned_stores;
	bool diagnose_protection;
};

/*
 * A direct assignment determines every bit.  AND and OR force only
 * the bits cleared or set by the constant operand.  XOR flips known
 * bits only when the other operand loads this same field.
 */
static bool
diagnose_flag_store(const struct function_context *context,
    const struct instruction *store, const struct lock_identity_key *key,
    const struct type_member *member)
{
	struct pseudo *source = store->target;
	struct known_flags flags;
	unsigned long long bits = bits_mask(store->size);
	unsigned long long changed;
	long long value;
	bool toggle = false;

	/* Narrow stores may truncate a promoted bitwise operation. */
	if (source->type == PSEUDO_REG && source->def != NULL &&
	    source->def->opcode == OP_TRUNC)
		source = source->def->src;
	if (!context_pseudo_constant(context, source, &value)) {
		struct instruction *op;

		if (source->type != PSEUDO_REG || source->def == NULL)
			return (false);
		op = source->def;
		if ((op->opcode != OP_AND && op->opcode != OP_OR &&
		    op->opcode != OP_XOR) || op->src2->type != PSEUDO_VAL)
			return (false);
		value = op->src2->value;
		bits &= op->opcode == OP_AND ? ~value : value;
		if (op->opcode == OP_XOR) {
			struct pseudo *load = op->src1;

			if (load->type == PSEUDO_REG && load->def != NULL &&
			    (load->def->opcode == OP_ZEXT ||
			    load->def->opcode == OP_SEXT))
				load = load->def->src;
			if (load->type != PSEUDO_REG || load->def == NULL ||
			    load->def->opcode != OP_LOAD ||
			    load->def->addr != store->addr ||
			    load->def->offset != store->offset ||
			    load->def->size != store->size)
				return (false);
			toggle = true;
		}
	}
	if (!locklint_known_flags_lookup(key, member, bits, &flags))
		return (false);
	changed = toggle ? flags.mask : (value ^ flags.value) & flags.mask;
	if (changed == 0)
		return (false);
	if ((changed & flags.value) != 0) {
		locklint_warning(LOCKLINT_DIAG_INVARIANT_STORE, store->pos,
		    "store to '%s::%s' clears bits 0x%llx required set "
		    "by KNOWN_FLAGS", flags.base_name, flags.path,
		    changed & flags.value);
	} else {
		locklint_warning(LOCKLINT_DIAG_INVARIANT_STORE, store->pos,
		    "store to '%s::%s' sets bits 0x%llx required clear "
		    "by KNOWN_FLAGS", flags.base_name, flags.path, changed);
	}
	return (true);
}

/*
 * A caller may have initialized the member by assignment.  Use an
 * existing incoming binding only for the same formal, member and offset.
 * Stores alone do not demand new bindings.
 */
static bool
store_incoming_value(const struct function_context *context,
    const struct instruction *store, const struct type_member *member,
    long long *value)
{
	const struct function_info *function = context->function;
	size_t index;

	if (store->addr->type != PSEUDO_ARG || store->addr->nr == 0)
		return (false);
	for (index = 0; index < function->member_demand_count; index++) {
		const struct member_demand *demand =
		    &function->member_demands[index];

		if (demand->member == member &&
		    demand->argument == store->addr->nr - 1 &&
		    demand->target_offset == store->offset)
			return (binding_environment_lookup_member(
			    context->bindings, demand->argument,
			    demand->target_offset, value));
	}
	return (false);
}

/*
 * Compare only established values.  An omitted initializer does not
 * establish zero, and a known null target differs from an unknown one.
 */
static bool
diagnose_tracked_store(const struct function_context *context,
    const struct instruction *store, const struct lock_identity_key *key,
    const struct type_member *member)
{
	struct symbol *type = member->representative->ctype.base_type;
	char *name;

	if (is_ptr_type(type)) {
		const struct object_identity *before, *after;
		struct pseudo *value = strip_function_pointer_casts(
		    store->target);

		if (!track_value_lookup_object(key->analysis_object,
		    key->target_offset, member, &before))
			return (false);
		if (value->type == PSEUDO_VAL && value->value == 0) {
			after = NULL;
		} else if (value->type == PSEUDO_SYM) {
			after = locklint_object_identity(context->function->tu,
			    value->sym);
			if (after == NULL)
				return (false);
		} else {
			return (false);
		}
		if (before == after)
			return (false);
		name = contract_member_selector(member);
		locklint_warning(LOCKLINT_DIAG_INVARIANT_STORE, store->pos,
		    "store to '%s' changes the TRACK_VALUE target "
		    "from '%s' to '%s'", name != NULL ? name :
		    show_ident(member->representative->ident),
		    before != NULL ? locklint_object_name(before) : "NULL",
		    after != NULL ? locklint_object_name(after) : "NULL");
	} else {
		long long before, after;

		if (!context_pseudo_constant(context, store->target, &after))
			return (false);
		if (!track_value_lookup_integer(key->analysis_object,
		    key->target_offset, member, &before) &&
		    !store_incoming_value(context, store, member, &before))
			return (false);
		before = bits_extend(before, store->size, is_signed_type(type));
		after = bits_extend(after, store->size, is_signed_type(type));
		if (before == after)
			return (false);
		name = contract_member_selector(member);
		locklint_warning(LOCKLINT_DIAG_INVARIANT_STORE, store->pos,
		    "store to '%s' changes the TRACK_VALUE value "
		    "from %lld to %lld", name != NULL ? name :
		    show_ident(member->representative->ident), before, after);
	}
	free(name);
	return (true);
}

/*
 * Check whole member stores after convergence.  Any reachable binding
 * can demonstrate a violation, but report each store only once.
 */
static void
diagnose_invariant_store(struct post_fixed_pass *pass,
    struct function_context *context, struct point_state *first,
    struct instruction *store, const struct locklint_access *access)
{
	const struct type_member *member;
	struct instruction *warned;
	struct point_state *point;
	struct symbol *type;
	bool tracked;

	member = type_member_lookup_exact(access->member);
	if (member == NULL || store->size == 0 || store->size > 64)
		return;
	type = type_node_strip(member->representative->ctype.base_type);
	if (type->type == SYM_ARRAY)
		type = type->ctype.base_type;
	if (store->size != type->bit_size)
		return;
	tracked = locklint_tracks_values() && locklint_tracks_member(member);
	if (!tracked && !locklint_has_known_flags())
		return;
	FOR_EACH_PTR(pass->warned_stores, warned) {
		if (warned == store)
			return;
	} END_FOR_EACH_PTR(warned);
	for (point = first; point != NULL && same_analysis_point(first, point);
	    point = AVL_NEXT(&context->point_states, point)) {
		struct lock_identity_key key;
		enum lock_analysis_object_type object_type;
		bool composed;

		if (context_access_key(context, point->state, access, &key,
		    &object_type, &composed) != 0 ||
		    object_type != LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY)
			continue;
		if ((tracked && diagnose_tracked_store(context, store, &key,
		    member)) || (locklint_has_known_flags() &&
		    diagnose_flag_store(context, store, &key, member))) {
			add_instruction(&pass->warned_stores, store);
			return;
		}
	}
}

static void
visit_post_fixed_access(struct function_context *context,
    struct point_state *first, struct instruction *instruction,
    const struct locklint_access *access, void *data_arg)
{
	struct post_fixed_pass *pass = data_arg;
	struct point_state *point_state;

	if (pass->analysis->check_locks && instruction->opcode == OP_STORE &&
	    (locklint_tracks_values() || locklint_has_known_flags()))
		diagnose_invariant_store(pass, context, first, instruction,
		    access);
	if (pass->diagnose_protection) {
		struct protected_access_diagnostic data = {
			.analysis = pass->analysis,
			.context = context,
			.first = first,
			.instruction = instruction,
			.findings = pass->findings
		};

		diagnose_protected_leaf(access, &data);
	}
	if (pass->audit == NULL)
		return;
	for (point_state = first; point_state != NULL &&
	    same_analysis_point(first, point_state);
	    point_state = AVL_NEXT(&context->point_states, point_state)) {
		struct competition_interval competition =
		    context_state_competition(point_state->state);
		struct lock_identity_key key;
		struct visibility_region region;
		enum lock_analysis_object_type object_type;
		enum semantic_visibility visibility =
		    SEMANTIC_VISIBILITY_VISIBLE;
		bool available;
		bool composed;
		int error;

		error = context_access_key(context, point_state->state, access,
		    &key, &object_type, &composed);
		if (error != 0)
			die("cannot identify protection audit datum: %s",
			    strerror(error));
		error = context_access_region(context, point_state->state,
		    access, &region, &available, &composed);
		if (error != 0)
			die("cannot identify protection audit region: %s",
			    strerror(error));
		if (available) {
			(void) context_state_effective_visibility(
			    point_state->state, region, &visibility);
		}
		if (visibility == SEMANTIC_VISIBILITY_INVISIBLE ||
		    (!competition.maximum_unbounded &&
		    competition.maximum <= 0))
			continue;
		protection_audit_result_observe(pass->audit, context->function,
		    access, instruction, key.analysis_object, key.target_offset,
		    point_state->state, instruction->opcode == OP_STORE);
	}
}

static int
compare_protected_access_call_position(const void *left_arg,
    const void *right_arg)
{
	const struct protected_access_call_witness *const *left = left_arg;
	const struct protected_access_call_witness *const *right = right_arg;
	struct position left_position =
	    (*left)->call_instruction->call_expr != NULL ?
	    (*left)->call_instruction->call_expr->pos :
	    (*left)->call_instruction->pos;
	struct position right_position =
	    (*right)->call_instruction->call_expr != NULL ?
	    (*right)->call_instruction->call_expr->pos :
	    (*right)->call_instruction->pos;
	int result;

	result = compare_transition_position(left_position, right_position);
	if (result != 0)
		return (result);
	return (strcmp(function_name((*left)->caller_function),
	    function_name((*right)->caller_function)));
}

/*
 * Emit each concrete root call that contributed a failing state.  The AVL
 * removes duplicate provenance paths; sorting by source position keeps output
 * independent of canonical context and pointer order.
 */
static void
emit_protected_access_call_witnesses(struct protected_access_finding *finding)
{
	struct protected_access_call_witness **ordered;
	struct protected_access_call_witness *witness;
	size_t count = avl_numnodes(&finding->call_witnesses);
	size_t index = 0;

	if (count > SIZE_MAX / sizeof (*ordered))
		die("protected access call witness allocation overflow");
	ordered = calloc(count, sizeof (*ordered));
	if (ordered == NULL && count != 0)
		die("cannot allocate ordered protected access call witnesses");
	for (witness = avl_first(&finding->call_witnesses); witness != NULL;
	    witness = AVL_NEXT(&finding->call_witnesses, witness))
		ordered[index++] = witness;
	if (count > 1) {
		qsort(ordered, count, sizeof (*ordered),
		    compare_protected_access_call_position);
	}
	for (index = 0; index < count; index++) {
		struct position pos =
		    ordered[index]->call_instruction->call_expr != NULL ?
		    ordered[index]->call_instruction->call_expr->pos :
		    ordered[index]->call_instruction->pos;

		locklint_info(pos, "protection was not established at this "
		    "call to '%s'", function_name(finding->function));
	}
	free(ordered);
}

/*
 * Explain which observed rwlock mode failed an access requirement.  Exact
 * contributors distinguish a definite mismatch from a mode seen on only
 * some paths.
 */
static void
emit_lock_mode_info(const struct protected_access_finding *finding,
    struct position pos, const char *lock, bool conditional)
{
	const char *held;
	const char *required;
	bool write_required =
	    finding->instruction->opcode == OP_STORE;

	if (finding->protection == LOCKLINT_PROTECTION_MUTEX) {
		held = "mutex-held";
		required = "";
	} else if (finding->observed_modes == LOCKLINT_MODE_READER) {
		held = "read-held";
		required = write_required ? "write-" : "read-";
	} else if (finding->observed_modes == LOCKLINT_MODE_WRITER) {
		held = "write-held";
		required = write_required ? "write-" : "read-";
	} else if ((finding->observed_modes &
	    (LOCKLINT_MODE_READER | LOCKLINT_MODE_WRITER)) != 0) {
		held = "held in multiple modes";
		required = write_required ? "write-" : "read-";
	} else {
		held = "held in an incompatible mode";
		required = write_required ? "write-" : "read-";
	}
	if (conditional) {
		locklint_info(pos, "required lock '%s' may be %s; "
		    "%sholding is required at this protected access",
		    lock, held, required);
	} else {
		locklint_info(pos, "required lock '%s' is %s; "
		    "%sholding is required at this protected access",
		    lock, held, required);
	}
}

/*
 * Report why the fixed point accepted or rejected one static protected
 * access.  Counts aggregate all reachable contexts for the instruction and
 * member path.
 */
static void
emit_protection_state(FILE *stream,
    const struct protected_access_finding *finding)
{
	char *member;
	struct position pos;

	if (stream == NULL || finding->required_modes == 0)
		return;
	member = locklint_access_name(&finding->access);
	pos = finding->instruction->access != NULL ?
	    finding->instruction->access->pos : finding->instruction->pos;
	(void) fprintf(stream, "%s:%u:%u: protection-state %s "
	    "member='%s' function=%s states=%zu lock=%zu invisible=%zu "
	    "no-competition=%zu conditional=%zu unprotected=%zu role=%zu\n",
	    stream_name(pos.stream), pos.line, pos.pos,
	    finding->instruction->opcode == OP_LOAD ? "load" : "store",
	    member, function_name(finding->function), finding->states,
	    finding->lock_protected, finding->invisible,
	    finding->no_competition, finding->state_conditional,
	    finding->state_unprotected, finding->role_protected);
	free(member);
}

static void
emit_protected_access_findings(struct analysis *analysis,
    avl_tree_t *findings)
{
	struct protected_access_finding *finding;

	while ((finding = avl_first(findings)) != NULL) {
		struct protected_access_call_witness *witness;
		char *member = locklint_access_name(&finding->access);
		struct position pos = finding->instruction->access != NULL ?
		    finding->instruction->access->pos :
		    finding->instruction->pos;

		emit_protection_state(analysis->protection_state_stream, finding);
		if (analysis->check_locks && finding->read_only_visible) {
			locklint_warning(LOCKLINT_DIAG_READ_ONLY_VISIBLE, pos,
			    "read-only data '%s' modified while visible to "
			    "competing threads", member);
		} else if (analysis->check_locks &&
		    finding->read_only_maybe_visible) {
			locklint_warning(LOCKLINT_DIAG_READ_ONLY_MAYBE_VISIBLE,
			    pos, "read-only data '%s' may be modified while "
			    "visible to competing threads", member);
		}
		if (analysis->check_locks && finding->unprotected) {
			char *lock =
			    locklint_access_name(&finding->protector);
			const char *holding =
			    finding->protection == LOCKLINT_PROTECTION_RWLOCK ?
			    (finding->instruction->opcode == OP_LOAD ?
			    "read-holding" : "write-holding") : "holding";

			locklint_warning(LOCKLINT_DIAG_UNPROTECTED_ACCESS, pos,
			    "protected member '%s' %s without %s '%s'",
			    member, finding->instruction->opcode == OP_LOAD ?
			    "read" : "modified", holding, lock);
			emit_protected_access_call_witnesses(finding);
			if ((finding->protection ==
			    LOCKLINT_PROTECTION_RWLOCK ||
			    finding->protection ==
			    LOCKLINT_PROTECTION_LOCK_ROLE) &&
			    finding->observed_modes != 0)
				emit_lock_mode_info(finding, pos, lock, false);
			free(lock);
		} else if (analysis->check_locks && finding->conditional) {
			locklint_warning(LOCKLINT_DIAG_CONDITIONAL_PROTECTION,
			    pos, "protection for member '%s' is not "
			    "established on every path", member);
			emit_protected_access_call_witnesses(finding);
			if (finding->observed_modes != 0) {
				char *lock =
				    locklint_access_name(&finding->protector);

				emit_lock_mode_info(finding, pos, lock, true);
				free(lock);
			}
		}
		free(member);
		while ((witness = avl_first(&finding->call_witnesses)) != NULL) {
			avl_remove(&finding->call_witnesses, witness);
			free(witness);
		}
		avl_destroy(&finding->call_witnesses);
		avl_remove(findings, finding);
		free(finding);
	}
}

static void
process_post_fixed_accesses(struct analysis *analysis,
    bool diagnose_protection, struct protection_audit_result *audit)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		avl_tree_t findings;
		struct post_fixed_pass pass = {
			.analysis = analysis,
			.findings = &findings,
			.audit = audit,
			.diagnose_protection = diagnose_protection
		};

		avl_create(&findings, compare_protected_access_finding,
		    sizeof (struct protected_access_finding),
		    offsetof(struct protected_access_finding, by_access));
		statistics.protected_contexts_enum++;
		if (audit != NULL)
			protection_audit_result_begin_function(audit);
		for_each_post_fixed_access(function, visit_post_fixed_access, &pass);
		free_ptr_list(&pass.warned_stores);
		if (audit != NULL)
			protection_audit_result_end_function(audit);
		if (diagnose_protection)
			emit_protected_access_findings(analysis, &findings);
		avl_destroy(&findings);
	}
	callgraph_iter_close(iterator);
}

struct assumed_call_finding {
	const struct instruction *instruction;
	const struct function_info *callee;
	const struct assumed_region *assumed;
	bool satisfied;
	bool definite_failure;
	bool conditional_failure;
	struct assumed_call_finding *next;
};

static bool
map_assumed_key_at_call(struct analysis *analysis,
    const struct function_context *caller, const struct function_info *callee,
    const struct semantic_state *state, const struct instruction *instruction,
    struct lock_identity_key source,
    enum lock_analysis_object_type source_type, bool normalize_formal,
    struct lock_identity_key *result,
    enum lock_analysis_object_type *result_type)
{
	const struct lock_identity *actual;
	struct symbol *formal;
	unsigned int argument;
	unsigned int caller_argument;

	*result = source;
	*result_type = source_type;
	if (!identity_formal_argument(callee, source, source_type, &argument))
		return (true);
	actual = call_argument_identity(analysis, caller, state, instruction,
	    argument);
	if ((source.target_offset > 0 &&
	    actual->key.target_offset >
	    INT64_MAX - source.target_offset) ||
	    (source.target_offset < 0 &&
	    actual->key.target_offset <
	    INT64_MIN - source.target_offset))
		die("mapped assumed-region offset is out of range");
	result->analysis_object = actual->key.analysis_object;
	result->target_offset =
	    actual->key.target_offset + source.target_offset;
	*result_type = actual->analysis_object_type;
	if (normalize_formal &&
	    identity_formal_argument(caller->function, actual->key,
	    actual->analysis_object_type, &caller_argument) &&
	    binding_environment_lookup(caller->bindings, caller_argument) ==
	    NULL && (formal = function_formal_argument(caller->function,
	    caller_argument)) != NULL) {
		result->analysis_object = formal;
		*result_type = LOCK_ANALYSIS_OBJECT_SYMBOL;
	}
	return (true);
}

static struct assumed_call_finding *
assumed_call_finding(struct assumed_call_finding ***tail,
    struct assumed_call_finding *findings, const struct instruction *instruction,
    const struct function_info *callee, const struct assumed_region *assumed)
{
	struct assumed_call_finding *finding;

	for (finding = findings; finding != NULL; finding = finding->next) {
		if (finding->instruction == instruction &&
		    finding->assumed == assumed)
			return (finding);
	}
	finding = calloc(1, sizeof (*finding));
	if (finding == NULL)
		die("cannot allocate assumed-protection call finding");
	finding->instruction = instruction;
	finding->callee = callee;
	finding->assumed = assumed;
	**tail = finding;
	*tail = &finding->next;
	return (finding);
}

static void
check_assumed_call_state(struct analysis *analysis,
    const struct function_context *caller, const struct instruction *instruction,
    const struct semantic_state *state, const struct function_info *callee,
    const struct assumed_region *assumed,
    struct assumed_call_finding *finding)
{
	struct lock_identity_key key = {
		.analysis_object = assumed->region.analysis_object,
		.target_offset = assumed->region.target_offset
	};
	struct visibility_region region;
	struct competition_interval competition;
	enum lock_analysis_object_type object_type;
	enum semantic_visibility visibility = SEMANTIC_VISIBILITY_VISIBLE;
	bool protected = false;

	if (!map_assumed_key_at_call(analysis, caller, callee, state, instruction,
	    key, assumed->object_type, true, &key, &object_type))
		return;
	(void) object_type;
	region = assumed->region;
	region.analysis_object = key.analysis_object;
	region.target_offset = key.target_offset;
	(void) context_state_effective_visibility(state, region, &visibility);
	if (visibility == SEMANTIC_VISIBILITY_INVISIBLE)
		protected = true;
	if (!protected && assumed->has_mutex) {
		struct lock_identity *mutex;
		struct lock_identity_key mutex_key;
		enum lock_analysis_object_type mutex_type;
		bool existed;
		int error;

		if (!map_assumed_key_at_call(analysis, caller, callee, state,
		    instruction, assumed->mutex, assumed->mutex_object_type,
		    false, &mutex_key, &mutex_type))
			return;
		error = lock_identity_intern(analysis->lock_identities,
		    mutex_key, mutex_type, &mutex, &existed);
		if (error != 0)
			die("cannot identify assumed-protection mutex: %s",
			    strerror(error));
		if (existed)
			analysis->counts.lock_identities_reused++;
		else
			analysis->counts.lock_identities_created++;
		if ((context_state_lock_modes(state, mutex) &
		    LOCKLINT_MODE_MUTEX) != 0)
			protected = true;
	}
	competition = context_state_competition(state);
	if (!protected && !competition.maximum_unbounded &&
	    competition.maximum <= 0)
		protected = true;
	if (protected) {
		finding->satisfied = true;
	} else if (competition.entry_condition ||
	    (!competition.minimum_unbounded && competition.minimum > 0)) {
		finding->definite_failure = true;
	} else {
		finding->conditional_failure = true;
	}
}

/*
 * Validate every exact state at each resolved call.  Findings are aggregated
 * only for reporting: one satisfied state makes other failures conditional,
 * matching the existing protected-access convention.
 */
static void
diagnose_assumed_calls(struct analysis *analysis)
{
	struct assumed_call_finding *findings = NULL;
	struct assumed_call_finding **tail = &findings;
	struct callgraph_iter *iterator;
	struct function_info *caller;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((caller = callgraph_iter_next(iterator)) != NULL) {
		struct function_context *context;

		statistics.assumed_call_contexts_enum++;
		for (context = avl_first(&caller->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&caller->contexts.contexts, context)) {
			struct point_state *point_state;

			statistics.assumed_call_point_states_enum++;
			for (point_state = avl_first(&context->point_states);
			    point_state != NULL;
			    point_state = AVL_NEXT(&context->point_states,
			    point_state)) {
				struct function_info *callee;
				struct assumed_region *assumed;

				if (point_state->point.next_instruction == NULL ||
				    point_state->point.next_instruction->opcode !=
				    OP_CALL)
					continue;
				callee = callgraph_callee(caller,
				    point_state->point.next_instruction);
				if (callee == NULL)
					continue;
				for (assumed = callee->assumed_regions;
				    assumed != NULL; assumed = assumed->next) {
					struct assumed_call_finding *finding;

					if (!assumed->valid)
						continue;
					finding = assumed_call_finding(&tail,
					    findings,
					    point_state->point.next_instruction,
					    callee, assumed);
					check_assumed_call_state(analysis,
					    context,
					    point_state->point.next_instruction,
					    point_state->state, callee, assumed,
					    finding);
				}
			}
		}
	}
	callgraph_iter_close(iterator);
	while (findings != NULL) {
		struct assumed_call_finding *next = findings->next;
		const char *callee_name =
		    findings->callee->ep->name->ident != NULL ?
		    show_ident(findings->callee->ep->name->ident) :
		    "<anonymous>";

		if (findings->definite_failure && !findings->satisfied &&
		    !findings->conditional_failure) {
			if (findings->assumed->has_mutex) {
				locklint_warning(LOCKLINT_DIAG_UNPROTECTED_ACCESS,
				    findings->instruction->pos,
				    "call to '%s' does not satisfy assumed "
				    "protection for '%s': requires holding '%s'",
				    callee_name, findings->assumed->name,
				    findings->assumed->mutex_name);
			} else {
				locklint_warning(LOCKLINT_DIAG_UNPROTECTED_ACCESS,
				    findings->instruction->pos,
				    "call to '%s' does not satisfy assumed "
				    "protection for '%s'", callee_name,
				    findings->assumed->name);
			}
		} else if (findings->definite_failure ||
		    findings->conditional_failure) {
			locklint_warning(LOCKLINT_DIAG_CONDITIONAL_PROTECTION,
			    findings->instruction->pos,
			    "assumed protection for '%s' at call to '%s' is "
			    "not established on every path",
			    findings->assumed->name, callee_name);
		}
		free(findings);
		findings = next;
	}
}

static void
diagnose_invalid_assumed_regions(void)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct assumed_region *assumed;

		for (assumed = function->assumed_regions; assumed != NULL;
		    assumed = assumed->next) {
			if (!assumed->valid) {
				locklint_warning(
				    LOCKLINT_DIAG_INVALID_ASSUMING_PROTECTED,
				    assumed->marker->pos,
				    "ASSUMING_PROTECTED has no object");
			}
		}
	}
	callgraph_iter_close(iterator);
}

static int
compare_lock_identity_pointer(const void *left_arg, const void *right_arg)
{
	const struct lock_identity *const *left = left_arg;
	const struct lock_identity *const *right = right_arg;

	return (AVL_PCMP(*left, *right));
}

static bool
callee_automatic_lock(const struct function_context *context,
    const struct lock_identity *lock)
{
	return (lock->analysis_object_type == LOCK_ANALYSIS_OBJECT_SYMBOL &&
	    !binding_contains_analysis_object(context->bindings,
	    lock->key.analysis_object));
}

struct caller_visible_return_lock {
	struct lock_identity_key source;
	enum lock_analysis_object_type source_type;
	struct locklint_access access;
	struct position origin_position;
	struct instruction *return_instruction;
	size_t held;
	size_t unheld;
	avl_node_t by_source;
};

struct caller_visible_return_function {
	struct function_info *function;
	avl_tree_t candidates;
	struct caller_visible_return_function *next;
	avl_node_t by_function;
};

static int
compare_caller_visible_return_function(const void *left_arg,
    const void *right_arg)
{
	const struct caller_visible_return_function *left = left_arg;
	const struct caller_visible_return_function *right = right_arg;

	return (AVL_PCMP(left->function, right->function));
}

static int
compare_caller_visible_return_lock(const void *left_arg,
    const void *right_arg)
{
	const struct caller_visible_return_lock *left = left_arg;
	const struct caller_visible_return_lock *right = right_arg;
	int result;

	result = AVL_PCMP(left->source.analysis_object,
	    right->source.analysis_object);
	if (result != 0)
		return (result);
	if (left->source.target_offset < right->source.target_offset)
		return (-1);
	if (left->source.target_offset > right->source.target_offset)
		return (1);
	return (0);
}

static bool
same_lock_identity_key(struct lock_identity_key left,
    struct lock_identity_key right)
{
	return (left.analysis_object == right.analysis_object &&
	    left.target_offset == right.target_offset);
}

static bool
function_declares_acquisition(struct function_info *function,
    struct lock_identity_key candidate)
{
	struct basic_block *block;

	FOR_EACH_PTR(function->ep->bbs, block) {
		struct instruction *instruction;

		FOR_EACH_PTR(block->insns, instruction) {
			struct locklint_access access;
			struct lock_identity_key declared;
			enum lock_analysis_object_type object_type;
			enum locklint_declared_lock_effect effect;
			const char *description;
			unsigned int mode;

			if (instruction->bb == NULL ||
			    !locklint_get_declared_lock_effect(function->tu,
			    instruction, &effect, &access) ||
			    !declared_acquisition_mode(effect, &mode,
			    &description) ||
			    function_access_coordinates(function, &access,
			    &declared, &object_type) != 0)
				continue;
			if (same_lock_identity_key(candidate, declared))
				return (true);
		} END_FOR_EACH_PTR(instruction);
	} END_FOR_EACH_PTR(block);
	return (false);
}

static bool
source_lock_caller_visible(struct function_info *function,
    struct lock_identity_key source,
    enum lock_analysis_object_type source_type)
{
	unsigned int argument;

	return (source_type == LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY ||
	    identity_formal_argument(function, source, source_type, &argument));
}

static bool
record_caller_visible_return_lock(avl_tree_t *candidates,
    const struct locklint_access *access,
    struct lock_identity_key source,
    enum lock_analysis_object_type source_type, struct position origin_position)
{
	struct caller_visible_return_lock key = {
		.source = source,
		.source_type = source_type,
		.access = *access,
		.origin_position = origin_position
	};
	struct caller_visible_return_lock *candidate;
	avl_index_t where;

	candidate = avl_find(candidates, &key, &where);
	if (candidate != NULL)
		return (false);
	candidate = calloc(1, sizeof (*candidate));
	if (candidate == NULL)
		die("cannot allocate caller-visible return lock");
	*candidate = key;
	avl_insert(candidates, candidate, where);
	return (true);
}

static void
collect_caller_visible_return_locks(struct function_info *function,
    avl_tree_t *candidates)
{
	struct basic_block *block;

	FOR_EACH_PTR(function->ep->bbs, block) {
		struct instruction *instruction;

		FOR_EACH_PTR(block->insns, instruction) {
			struct caller_visible_return_lock key = { 0 };
			enum locklint_lock_action action;
			enum locklint_lock_mode mode;

			action = locklint_get_lock_action(function->tu,
			    instruction, &key.access, &mode);
			if ((action != LOCKLINT_LOCK_ACQUIRE &&
			    action != LOCKLINT_LOCK_RESULT_ACQUIRE &&
			    action != LOCKLINT_LOCK_TRY_ACQUIRE &&
			    action != LOCKLINT_LOCK_TRY_ACQUIRE_ZERO) ||
			    key.access.root == NULL ||
			    function_access_coordinates(function, &key.access,
			    &key.source, &key.source_type) != 0)
				continue;
			if (!source_lock_caller_visible(function, key.source,
			    key.source_type))
				continue;
			(void) record_caller_visible_return_lock(candidates,
			    &key.access, key.source, key.source_type,
			    instruction->call_expr != NULL ?
			    instruction->call_expr->pos : instruction->pos);
		} END_FOR_EACH_PTR(instruction);
	} END_FOR_EACH_PTR(block);
}

static struct caller_visible_return_function *
caller_visible_return_function(avl_tree_t *functions,
    struct function_info *function)
{
	struct caller_visible_return_function key = {
		.function = function
	};

	return (avl_find(functions, &key, NULL));
}

static bool
propagate_caller_visible_return_lock(struct function_info *caller,
    struct instruction *call, struct function_info *callee,
    const struct caller_visible_return_lock *source, avl_tree_t *candidates)
{
	struct locklint_access access;
	struct lock_identity_key key;
	enum lock_analysis_object_type object_type;
	unsigned int argument;

	if (identity_formal_argument(callee, source->source,
	    source->source_type, &argument)) {
		struct locklint_access base;

		if (!locklint_get_call_argument_access(caller->tu, call,
		    argument, &base))
			return (false);
		locklint_rebase_access(&base, &source->access, &access);
	} else {
		access = source->access;
	}
	if (function_access_coordinates(caller, &access, &key,
	    &object_type) != 0)
		return (false);
	if (!source_lock_caller_visible(caller, key, object_type))
		return (false);
	return (record_caller_visible_return_lock(candidates, &access, key,
	    object_type, call->call_expr != NULL ?
	    call->call_expr->pos : call->pos));
}

static void
propagate_caller_visible_return_locks(avl_tree_t *functions,
    struct caller_visible_return_function *list)
{
	bool changed;

	do {
		struct caller_visible_return_function *caller;

		changed = false;
		for (caller = list; caller != NULL; caller = caller->next) {
			struct basic_block *block;

			FOR_EACH_PTR(caller->function->ep->bbs, block) {
				struct instruction *instruction;

				FOR_EACH_PTR(block->insns, instruction) {
					struct caller_visible_return_function *source;
					struct caller_visible_return_lock *candidate;
					struct function_info *callee;

					if (instruction->bb == NULL ||
					    instruction->opcode != OP_CALL)
						continue;
					callee = callgraph_callee(caller->function,
					    instruction);
					if (callee == NULL ||
					    (source =
					    caller_visible_return_function(functions,
					    callee)) == NULL)
						continue;
					for (candidate =
					    avl_first(&source->candidates);
					    candidate != NULL; ) {
						struct caller_visible_return_lock *next =
						    AVL_NEXT(&source->candidates,
						    candidate);

						if (propagate_caller_visible_return_lock(
						    caller->function, instruction,
						    callee, candidate,
						    &caller->candidates))
							changed = true;
						candidate = next;
					}
				} END_FOR_EACH_PTR(instruction);
			} END_FOR_EACH_PTR(block);
		}
	} while (changed);
}

static void
observe_caller_visible_returns(struct analysis *analysis,
    struct function_info *function, avl_tree_t *candidates)
{
	struct function_context *context;

	statistics.caller_return_contexts_enum++;
	for (context = avl_first(&function->contexts.contexts);
	    context != NULL;
	    context = AVL_NEXT(&function->contexts.contexts, context)) {
		struct caller_visible_return_lock *candidate;

		if (!context_has_analysis_root(context) ||
		    context->kind == FUNCTION_CONTEXT_ASYNC_ENTRY)
			continue;
		for (candidate = avl_first(candidates); candidate != NULL;
		    candidate = AVL_NEXT(candidates, candidate)) {
			struct point_state *point_state;

			statistics.caller_return_point_states_enum++;
			for (point_state = avl_first(&context->point_states);
			    point_state != NULL; point_state = AVL_NEXT(
			    &context->point_states, point_state)) {
				struct lock_identity *identity;
				bool composed;
				bool existed;
				int error;

				if (point_state->point.next_instruction == NULL ||
				    point_state->point.next_instruction->opcode !=
				    OP_RET)
					continue;
				error = context_access_identity(analysis, context,
				    point_state->state, &candidate->access,
				    &identity, &existed, &composed);
				if (error != 0)
					die("cannot identify caller-visible return "
					    "lock: %s", strerror(error));
				if (!existed ||
				    context_state_lock_modes(
				    context->entry_state, identity) != 0)
					continue;
				if (candidate->return_instruction == NULL ||
				    compare_transition_position(
				    point_state->point.next_instruction->pos,
				    candidate->return_instruction->pos) < 0)
					candidate->return_instruction =
					    point_state->point.next_instruction;
				if (context_state_lock_modes(point_state->state,
				    identity) != 0) {
					if (candidate->held == SIZE_MAX)
						die("held return state count overflow");
					candidate->held++;
				} else {
					if (candidate->unheld == SIZE_MAX)
						die("unheld return state count overflow");
					candidate->unheld++;
				}
			}
		}
	}
}

static int
compare_caller_visible_return_position(const void *left_arg,
    const void *right_arg)
{
	const struct caller_visible_return_lock *const *left = left_arg;
	const struct caller_visible_return_lock *const *right = right_arg;
	int result;

	result = compare_transition_position((*left)->origin_position,
	    (*right)->origin_position);
	if (result != 0)
		return (result);
	return (compare_caller_visible_return_lock(*left, *right));
}

static void
report_caller_visible_returns(struct function_info *function,
    avl_tree_t *candidates)
{
	struct caller_visible_return_lock **ordered;
	struct caller_visible_return_lock *candidate;
	size_t count = avl_numnodes(candidates);
	size_t index = 0;

	if (count > SIZE_MAX / sizeof (*ordered))
		die("return lock ordering allocation overflow");
	ordered = calloc(count, sizeof (*ordered));
	if (ordered == NULL && count != 0)
		die("cannot allocate return lock ordering");
	for (candidate = avl_first(candidates); candidate != NULL;
	    candidate = AVL_NEXT(candidates, candidate))
		ordered[index++] = candidate;
	qsort(ordered, count, sizeof (*ordered),
	    compare_caller_visible_return_position);
	for (index = 0; index < count; index++) {
		char *name;

		candidate = ordered[index];
		if (candidate->held != 0 &&
		    !function_declares_acquisition(function,
		    candidate->source)) {
			name = locklint_access_name(&candidate->access);
			if (candidate->unheld == 0) {
				locklint_warning(
				    LOCKLINT_DIAG_LOCK_HELD_ON_RETURN,
				    candidate->return_instruction->pos,
				    "lock '%s' held on return from '%s'", name,
				    function_name(function));
			} else {
				locklint_warning(
				    LOCKLINT_DIAG_LOCK_MAYBE_HELD_ON_RETURN,
				    candidate->return_instruction->pos,
				    "lock '%s' held on only some paths "
				    "returning from '%s'", name,
				    function_name(function));
			}
			free(name);
		}
		avl_remove(candidates, candidate);
		free(candidate);
	}
	free(ordered);
}

/*
 * Diagnose direct automatic locals which remain newly held at one return.
 * Caller-visible locks require declared-effect handling before they can be
 * checked here.
 */
static struct point_state *
diagnose_local_locks_at_return(struct function_context *context,
    struct point_state *first)
{
	const struct lock_identity **candidates;
	struct point_state *point_state;
	struct instruction *insn = first->point.next_instruction;
	size_t candidate_capacity = 0;
	size_t candidate_count = 0;
	size_t state_count = 0;
	size_t index;

	for (point_state = first; point_state != NULL &&
	    same_analysis_point(first, point_state);
	    point_state = AVL_NEXT(&context->point_states, point_state)) {
		size_t lock_count = point_state->state->locks->count;

		if (lock_count > SIZE_MAX - candidate_capacity)
			die("return lock candidate count overflow");
		candidate_capacity += lock_count;
		if (state_count == SIZE_MAX)
			die("return state count overflow");
		state_count++;
	}
	if (candidate_capacity > SIZE_MAX / sizeof (*candidates))
		die("return lock candidate allocation overflow");
	candidates = calloc(candidate_capacity, sizeof (*candidates));
	if (candidates == NULL && candidate_capacity != 0)
		die("cannot allocate return lock candidates");
	for (point_state = first; point_state != NULL &&
	    same_analysis_point(first, point_state);
	    point_state = AVL_NEXT(&context->point_states, point_state)) {
		const struct semantic_lock_set *locks =
		    point_state->state->locks;

		for (index = 0; index < locks->count; index++) {
			const struct lock_identity *lock =
			    locks->entries[index].lock;

			if (context_state_lock_modes(context->entry_state,
			    lock) == 0 &&
			    callee_automatic_lock(context, lock))
				candidates[candidate_count++] = lock;
		}
	}
	if (candidate_count > 1) {
		qsort(candidates, candidate_count, sizeof (*candidates),
		    compare_lock_identity_pointer);
	}
	for (index = 0; index < candidate_count; index++) {
		const struct lock_identity *lock = candidates[index];
		const struct symbol *symbol = lock->key.analysis_object;
		const char *name = symbol->ident != NULL ?
		    show_ident(symbol->ident) : "<unknown>";
		const char *function = context->function->ep->name->ident != NULL ?
		    show_ident(context->function->ep->name->ident) :
		    "<anonymous>";
		size_t held_count = 0;

		if (index != 0 && candidates[index - 1] == lock)
			continue;
		for (point_state = first; point_state != NULL &&
		    same_analysis_point(first, point_state);
		    point_state = AVL_NEXT(&context->point_states, point_state)) {
			if (context_state_lock_modes(point_state->state,
			    lock) != 0)
				held_count++;
		}
		if (held_count == state_count) {
			locklint_warning(LOCKLINT_DIAG_LOCK_HELD_ON_RETURN,
			    insn->pos, "lock '%s' held on return from '%s'",
			    name, function);
		} else {
			locklint_warning(LOCKLINT_DIAG_LOCK_MAYBE_HELD_ON_RETURN,
			    insn->pos, "lock '%s' held on only some paths "
			    "returning from '%s'", name, function);
		}
	}
	free(candidates);
	return (point_state);
}

static void
diagnose_locks_on_return(struct analysis *analysis)
{
	struct caller_visible_return_function *functions = NULL;
	struct caller_visible_return_function **tail = &functions;
	struct caller_visible_return_function *entry;
	struct callgraph_iter *iterator;
	struct function_info *function;
	avl_tree_t by_function;
	int error;

	avl_create(&by_function, compare_caller_visible_return_function,
	    sizeof (struct caller_visible_return_function),
	    offsetof(struct caller_visible_return_function, by_function));
	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		entry = calloc(1, sizeof (*entry));
		if (entry == NULL)
			die("cannot allocate return lock function");
		entry->function = function;
		avl_create(&entry->candidates,
		    compare_caller_visible_return_lock,
		    sizeof (struct caller_visible_return_lock),
		    offsetof(struct caller_visible_return_lock, by_source));
		collect_caller_visible_return_locks(function,
		    &entry->candidates);
		avl_add(&by_function, entry);
		*tail = entry;
		tail = &entry->next;
	}
	callgraph_iter_close(iterator);
	propagate_caller_visible_return_locks(&by_function, functions);
	while ((entry = functions) != NULL) {
		struct function_context *context;

		functions = entry->next;
		function = entry->function;
		statistics.local_return_contexts_enum++;
		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context)) {
			struct point_state *point_state;

			statistics.local_return_point_states_enum++;
			point_state = avl_first(&context->point_states);
			if (!context_has_analysis_root(context) ||
			    context->kind == FUNCTION_CONTEXT_ASYNC_ENTRY)
				continue;
			while (point_state != NULL) {
				if (point_state->point.next_instruction == NULL ||
				    point_state->point.next_instruction->opcode !=
				    OP_RET) {
					point_state = AVL_NEXT(
					    &context->point_states, point_state);
					continue;
				}
				point_state = diagnose_local_locks_at_return(
				    context, point_state);
			}
		}
		observe_caller_visible_returns(analysis, function,
		    &entry->candidates);
		report_caller_visible_returns(function, &entry->candidates);
		avl_destroy(&entry->candidates);
		avl_remove(&by_function, entry);
		free(entry);
	}
	avl_destroy(&by_function);
}

static void
measure_point_states(struct analysis_measurements *measurements,
    struct function_context *context)
{
	struct point_state *point_state;
	struct point_state *previous = NULL;
	size_t states_at_point = 0;
	size_t point_states = context_point_state_count(context);

	distribution_add(&measurements->point_states_per_context, point_states,
	    context->function);
	memory_add(&measurements->point_state_bytes, point_states,
	    sizeof (struct point_state));
	statistics.measurement_point_states_enum++;
	for (point_state = avl_first(&context->point_states);
	    point_state != NULL;
	    point_state = AVL_NEXT(&context->point_states, point_state)) {
		if (previous != NULL &&
		    !same_analysis_point(previous, point_state)) {
			distribution_add(
			    &measurements->states_per_analysis_point,
			    states_at_point, context->function);
			states_at_point = 0;
		}
		states_at_point++;
		previous = point_state;
	}
	if (states_at_point != 0) {
		distribution_add(&measurements->states_per_analysis_point,
		    states_at_point, context->function);
	}
}

static void
measure_context(struct analysis_measurements *measurements,
    struct function_context *context)
{
	size_t count;

	measure_point_states(measurements, context);

	count = dependency_exit_count(context);
	distribution_add(&measurements->exits_per_context, count,
	    context->function);
	memory_add(&measurements->exit_bytes, count,
	    sizeof (struct context_exit));

	count = dependency_continuation_count(context);
	distribution_add(&measurements->continuations_per_context, count,
	    context->function);
	memory_add(&measurements->continuation_bytes, count,
	    sizeof (struct continuation));

	count = provenance_edge_count(context);
	distribution_add(&measurements->provenance_edges_per_context, count,
	    context->function);
	memory_add(&measurements->provenance_edge_bytes, count,
	    sizeof (struct provenance_edge));
}

/*
 * Measure retained records in one pass after the fixed point.  AVL order
 * groups point states by analysis point, so no temporary point index or
 * per-owner sample array is needed.
 */
static void
measure_collections(struct analysis *analysis)
{
	struct analysis_measurements *measurements = &analysis->measurements;
	struct callgraph_iter *iterator;
	struct function_info *function;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct binding_environment *bindings;
		struct function_context *context;
		struct semantic_lock_set *locks;
		struct semantic_visibility_set *visibility;
		struct semantic_target_set *targets;
		struct semantic_alias_set *aliases;
		struct semantic_state *state;
		size_t contexts = context_count(function);
		size_t binding_environments =
		    binding_environment_count(&function->bindings);
		size_t states = context_state_count(function);
		size_t visibility_sets =
		    context_visibility_set_count(function);
		size_t target_sets = context_target_set_count(function);
		size_t alias_sets = avl_numnodes(&function->contexts.alias_sets);

		measurements->stored_target_demands +=
		    function->stored_target_demand_count;
		memory_add(&measurements->stored_target_demand_bytes,
		    function->stored_target_demand_capacity,
		    sizeof (*function->stored_target_demands));
		memory_add(&measurements->tracked_access_bytes,
		    function->tracked_access_count,
		    sizeof (*function->tracked_accesses));
		memory_add(&measurements->member_demand_bytes,
		    function->member_demand_count,
		    sizeof (*function->member_demands));
		measurements->operation_family_profiles +=
		    function->operation_family_profile_count;
		memory_add(&measurements->operation_family_profile_bytes,
		    function->operation_family_profile_count,
		    sizeof (struct operation_family_profile));
		if (function->operation_family_profile_count != 0) {
			struct operation_family_profile *profile;

			for (profile =
			    avl_first(&function->operation_family_profiles);
			    profile != NULL;
			    profile = AVL_NEXT(
			    &function->operation_family_profiles, profile)) {
				measurements->
				    operation_family_profile_entries +=
				    profile->count;
				memory_add(&measurements->
				    operation_family_profile_bytes,
				    profile->count,
				    sizeof (struct operation_family_entry));
			}
		}
		distribution_add(&measurements->contexts_per_function, contexts,
		    function);
		distribution_add(
		    &measurements->binding_environments_per_function,
		    binding_environments, function);
		statistics.measurement_binding_environments_enum++;
		for (bindings = avl_first(&function->bindings.environments);
		    bindings != NULL;
		    bindings = AVL_NEXT(&function->bindings.environments,
		    bindings)) {
			distribution_add(
			    &measurements->bindings_per_environment,
			    bindings->count + bindings->derived_count +
			    bindings->target_count + bindings->constant_count,
			    function);
			memory_add(
			    &measurements->binding_environment_bytes, 1,
			    sizeof (*bindings) +
			    bindings->count * sizeof (*bindings->entries) +
			    bindings->derived_count *
			    sizeof (*bindings->derived_entries) +
			    bindings->target_count *
			    sizeof (*bindings->target_entries) +
			    bindings->constant_count *
			    sizeof (*bindings->constant_entries));
		}
		distribution_add(&measurements->semantic_states_per_function,
		    states, function);
		distribution_add(&measurements->visibility_sets_per_function,
		    visibility_sets, function);
		distribution_add(&measurements->target_sets_per_function,
		    target_sets, function);
		distribution_add(&measurements->alias_sets_per_function,
		    alias_sets, function);
		memory_add(&measurements->visibility_sets_created,
		    context_visibility_sets_created(function), 1);
		memory_add(&measurements->visibility_sets_reused,
		    context_visibility_sets_reused(function), 1);
		statistics.measurement_semantic_states_enum++;
		for (state = avl_first(&function->contexts.semantic_states);
		    state != NULL;
		    state = AVL_NEXT(&function->contexts.semantic_states, state)) {
			distribution_add(
			    &measurements->locks_per_semantic_state,
			    context_state_lock_count(state), function);
			distribution_add(
			    &measurements->visibility_per_semantic_state,
			    context_state_visibility_count(state), function);
			distribution_add(
			    &measurements->targets_per_semantic_state,
			    context_state_target_count(state), function);
			distribution_add(
			    &measurements->aliases_per_semantic_state,
			    context_state_alias_count(state), function);
		}
		for (locks = avl_first(&function->contexts.lock_sets);
		    locks != NULL;
		    locks = AVL_NEXT(&function->contexts.lock_sets, locks)) {
			memory_add(&measurements->lock_set_bytes, 1,
			    sizeof (*locks) +
			    locks->count * sizeof (*locks->entries));
		}
		for (visibility =
		    avl_first(&function->contexts.visibility_sets);
		    visibility != NULL;
		    visibility = AVL_NEXT(&function->contexts.visibility_sets,
		    visibility)) {
			distribution_add(
			    &measurements->visibility_entries_per_set,
			    visibility->count, function);
			memory_add(&measurements->visibility_set_bytes, 1,
			    sizeof (*visibility) +
			    visibility->count *
			    sizeof (*visibility->entries));
		}
		for (targets = avl_first(&function->contexts.target_sets);
		    targets != NULL;
		    targets = AVL_NEXT(&function->contexts.target_sets,
		    targets)) {
			distribution_add(
			    &measurements->target_entries_per_set,
			    targets->count, function);
			memory_add(&measurements->target_set_bytes, 1,
			    sizeof (*targets) +
			    targets->count * sizeof (*targets->entries));
		}
		for (aliases = avl_first(&function->contexts.alias_sets);
		    aliases != NULL;
		    aliases = AVL_NEXT(&function->contexts.alias_sets,
		    aliases)) {
			distribution_add(
			    &measurements->alias_entries_per_set,
			    aliases->count, function);
			memory_add(&measurements->alias_set_bytes, 1,
			    sizeof (*aliases) +
			    aliases->count * sizeof (*aliases->entries));
		}
		memory_add(&measurements->context_bytes, contexts,
		    sizeof (struct function_context));
		memory_add(&measurements->semantic_state_bytes, states,
		    sizeof (struct semantic_state));

		statistics.measurement_contexts_enum++;
		for (context = avl_first(&function->contexts.contexts);
		    context != NULL;
		    context = AVL_NEXT(&function->contexts.contexts, context))
			measure_context(measurements, context);
	}
	callgraph_iter_close(iterator);
	measurements->operation_family_index_keys =
	    avl_numnodes(&analysis->operation_families.entries);
	measurements->operation_family_index_candidates =
	    analysis->operation_families.candidate_count;
	{
		struct operation_family_index_entry *entry;

		for (entry = avl_first(&analysis->operation_families.entries);
		    entry != NULL;
		    entry = AVL_NEXT(&analysis->operation_families.entries,
		    entry)) {
			memory_add(&measurements->operation_family_index_bytes, 1,
			    sizeof (*entry));
			memory_add(&measurements->operation_family_index_bytes,
			    entry->candidate_count,
			    sizeof (struct operation_family_index_candidate));
		}
	}
}

static void
show_distribution(FILE *stream, const char *name,
    const struct distribution *distribution)
{
	size_t counts[DISTRIBUTION_POWER_BUCKETS + 2];
	size_t first = 0;
	size_t last = 0;
	size_t largest = 0;
	size_t index;

	(void) fprintf(stream,
	    "distribution %s samples %zu total %zu max %zu\n",
	    name, distribution->samples, distribution->total,
	    distribution->maximum);
	for (index = 0; index <= DISTRIBUTION_POWER_BUCKETS; index++)
		counts[index] = distribution->buckets[index];
	counts[DISTRIBUTION_POWER_BUCKETS + 1] = distribution->overflow;
	for (index = 0; index < sizeof (counts) / sizeof (counts[0]); index++) {
		if (counts[index] == 0)
			continue;
		if (largest == 0)
			first = index;
		last = index;
		if (counts[index] > largest)
			largest = counts[index];
	}
	(void) fprintf(stream,
	    "         range |----------------------------------------| "
	    "count\n");
	for (index = first; largest != 0 && index <= last; index++) {
		char label[32];
		size_t stars;
		size_t column;

		if (index == 0) {
			(void) snprintf(label, sizeof (label), "0");
		} else if (index <= DISTRIBUTION_POWER_BUCKETS) {
			size_t lower = (size_t)1 << (index - 1);
			size_t upper = ((size_t)1 << index) - 1;

			if (lower == upper) {
				(void) snprintf(label, sizeof (label), "%zu", lower);
			} else {
				(void) snprintf(label, sizeof (label), "%zu-%zu",
				    lower, upper);
			}
		} else {
			(void) snprintf(label, sizeof (label), "%u+",
			    1U << DISTRIBUTION_POWER_BUCKETS);
		}
		stars = (size_t)((long double)counts[index] *
		    DISTRIBUTION_BAR_WIDTH / largest);
		if (counts[index] != 0 && stars == 0)
			stars = 1;
		(void) fprintf(stream, "%14s |", label);
		for (column = 0; column < DISTRIBUTION_BAR_WIDTH; column++)
			(void) fputc(column < stars ? '*' : ' ', stream);
		(void) fprintf(stream, "| %zu\n", counts[index]);
	}
	(void) fputc('\n', stream);
}

static const char *
function_name(const struct function_info *function)
{
	struct ident *ident = function->ep->name->ident;

	return (ident != NULL ? show_ident(ident) : "<anonymous>");
}

static void
show_maximum_owner(FILE *stream, const char *name,
    const struct distribution *distribution)
{
	const struct function_info *owner = distribution->maximum_owner;

	if (owner == NULL)
		return;
	(void) fprintf(stream, "maximum %s %zu function %s tu=%s\n",
	    name, distribution->maximum, function_name(owner),
	    locklint_translation_unit_file(owner->tu));
}

static size_t
retained_collection_bytes(const struct analysis_measurements *measurements)
{
	size_t total = measurements->semantic_state_bytes;
	size_t values[] = {
		measurements->lock_identity_bytes,
		measurements->binding_environment_bytes,
		measurements->lock_set_bytes,
		measurements->visibility_set_bytes,
		measurements->target_set_bytes,
		measurements->alias_set_bytes,
		measurements->stored_target_demand_bytes,
		measurements->tracked_access_bytes,
		measurements->member_demand_bytes,
		measurements->operation_family_profile_bytes,
		measurements->operation_family_index_bytes,
		measurements->context_bytes,
		measurements->point_state_bytes,
		measurements->exit_bytes,
		measurements->continuation_bytes,
		measurements->provenance_edge_bytes
	};
	size_t index;

	for (index = 0; index < sizeof (values) / sizeof (values[0]); index++) {
		if (values[index] > SIZE_MAX - total)
			die("retained collection memory estimate overflow");
		total += values[index];
	}
	return (total);
}

static void
measure_lock_identities(struct analysis *analysis)
{
	struct analysis_measurements *measurements = &analysis->measurements;
	struct lock_identity *identity;
	const void *previous_analysis_object = NULL;

	for (identity = lock_identity_first(analysis->lock_identities);
	    identity != NULL;
	    identity = lock_identity_next(analysis->lock_identities, identity)) {
		if (identity->key.analysis_object != previous_analysis_object) {
			measurements->lock_identity_analysis_objects++;
			previous_analysis_object = identity->key.analysis_object;
		}
		if (identity->analysis_object_type <
		    LOCK_ANALYSIS_OBJECT_UNSPECIFIED ||
		    identity->analysis_object_type >
		    LOCK_ANALYSIS_OBJECT_PSEUDO) {
			die("invalid lock analysis-object type");
		}
		measurements->lock_identity_types[
		    identity->analysis_object_type]++;
	}
}

static void
show_counts(FILE *stream, const struct analysis *analysis)
{
	const struct analysis_counts *counts = &analysis->counts;
	const struct analysis_measurements *measurements =
	    &analysis->measurements;

	(void) fprintf(stream, "roots %zu\n", counts->roots);
	(void) fprintf(stream, "functions %zu\n", counts->functions);
	(void) fprintf(stream, "semantic-states created %zu reused %zu\n",
	    counts->semantic_states_created, counts->semantic_states_reused);
	(void) fprintf(stream,
	    "visibility-sets created %zu reused %zu retained %zu\n",
	    measurements->visibility_sets_created,
	    measurements->visibility_sets_reused,
	    measurements->visibility_entries_per_set.samples);
	(void) fprintf(stream, "binding-environments created %zu reused %zu\n",
	    counts->binding_environments_created,
	    counts->binding_environments_reused);
	(void) fprintf(stream, "binding-identities composed %zu\n",
	    counts->binding_identities_composed);
	(void) fprintf(stream, "contexts created %zu reused %zu\n",
	    counts->contexts_created, counts->contexts_reused);
	(void) fprintf(stream, "point-states created %zu reused %zu\n",
	    counts->point_states_created, counts->point_states_reused);
	(void) fprintf(stream, "exits created %zu reused %zu\n",
	    counts->exits_created, counts->exits_reused);
	(void) fprintf(stream, "continuations created %zu reused %zu\n",
	    counts->continuations_created, counts->continuations_reused);
	(void) fprintf(stream, "provenance-edges created %zu reused %zu\n",
	    counts->provenance_edges_created,
	    counts->provenance_edges_reused);
	(void) fprintf(stream, "reactivations %zu\n", counts->reactivations);
	(void) fprintf(stream, "worklist peak %zu\n",
	    analysis->worklist.peak_length);
	(void) fprintf(stream, "stored-target-demands %zu\n",
	    measurements->stored_target_demands);
	(void) fprintf(stream, "operation-family-profiles %zu\n",
	    measurements->operation_family_profiles);
	(void) fprintf(stream, "operation-family-profile-entries %zu\n",
	    measurements->operation_family_profile_entries);
	(void) fprintf(stream, "operation-family-index-keys %zu\n",
	    measurements->operation_family_index_keys);
	(void) fprintf(stream, "operation-family-index-candidates %zu\n",
	    measurements->operation_family_index_candidates);
	(void) fprintf(stream,
	    "lock-identities created %zu reused %zu unresolved %zu "
	    "retained %zu\n", counts->lock_identities_created,
	    counts->lock_identities_reused,
	    counts->lock_identities_unresolved,
	    measurements->lock_identities);
	(void) fprintf(stream, "lock-transitions applied %zu deferred %zu\n",
	    counts->lock_transitions_applied,
	    counts->lock_transitions_deferred);
	(void) fprintf(stream,
	    "visibility-transitions applied %zu deferred %zu unresolved %zu\n",
	    counts->visibility_transitions_applied,
	    counts->visibility_transitions_deferred,
	    counts->visibility_transitions_unresolved);
	(void) fprintf(stream,
	    "wait-exemption-transitions applied %zu deferred %zu "
	    "unresolved %zu\n",
	    counts->wait_exemption_transitions_applied,
	    counts->wait_exemption_transitions_deferred,
	    counts->wait_exemption_transitions_unresolved);
	(void) fprintf(stream,
	    "competition-transitions applied %zu backedges-widened %zu "
	    "backedges-covered %zu\n",
	    counts->competition_transitions_applied,
	    counts->competition_backedges_widened,
	    counts->competition_backedges_covered);
	(void) fprintf(stream, "return-states mapped %zu locks-filtered %zu\n",
	    counts->return_states_mapped, counts->return_locks_filtered);
	(void) fprintf(stream,
	    "lock-identity-types unspecified %zu object %zu symbol %zu "
	    "pseudo %zu\n",
	    measurements->lock_identity_types[
	    LOCK_ANALYSIS_OBJECT_UNSPECIFIED],
	    measurements->lock_identity_types[
	    LOCK_ANALYSIS_OBJECT_OBJECT_IDENTITY],
	    measurements->lock_identity_types[LOCK_ANALYSIS_OBJECT_SYMBOL],
	    measurements->lock_identity_types[LOCK_ANALYSIS_OBJECT_PSEUDO]);
	(void) fprintf(stream, "lock-identity-analysis-objects %zu\n",
	    measurements->lock_identity_analysis_objects);
	show_distribution(stream, "contexts/function",
	    &measurements->contexts_per_function);
	show_distribution(stream, "binding-environments/function",
	    &measurements->binding_environments_per_function);
	show_distribution(stream, "bindings/environment",
	    &measurements->bindings_per_environment);
	show_distribution(stream, "semantic-states/function",
	    &measurements->semantic_states_per_function);
	show_distribution(stream, "visibility-sets/function",
	    &measurements->visibility_sets_per_function);
	show_distribution(stream, "visibility-entries/set",
	    &measurements->visibility_entries_per_set);
	show_distribution(stream, "target-sets/function",
	    &measurements->target_sets_per_function);
	show_distribution(stream, "target-entries/set",
	    &measurements->target_entries_per_set);
	show_distribution(stream, "alias-sets/function",
	    &measurements->alias_sets_per_function);
	show_distribution(stream, "alias-entries/set",
	    &measurements->alias_entries_per_set);
	show_distribution(stream, "point-states/context",
	    &measurements->point_states_per_context);
	show_distribution(stream, "states/analysis-point",
	    &measurements->states_per_analysis_point);
	show_distribution(stream, "exits/context",
	    &measurements->exits_per_context);
	show_distribution(stream, "continuations/context",
	    &measurements->continuations_per_context);
	show_distribution(stream, "provenance-edges/context",
	    &measurements->provenance_edges_per_context);
	show_distribution(stream, "locks/semantic-state",
	    &measurements->locks_per_semantic_state);
	show_distribution(stream, "visibility/semantic-state",
	    &measurements->visibility_per_semantic_state);
	show_distribution(stream, "targets/semantic-state",
	    &measurements->targets_per_semantic_state);
	show_distribution(stream, "aliases/semantic-state",
	    &measurements->aliases_per_semantic_state);
	show_maximum_owner(stream, "contexts/function",
	    &measurements->contexts_per_function);
	show_maximum_owner(stream, "binding-environments/function",
	    &measurements->binding_environments_per_function);
	show_maximum_owner(stream, "bindings/environment",
	    &measurements->bindings_per_environment);
	show_maximum_owner(stream, "semantic-states/function",
	    &measurements->semantic_states_per_function);
	show_maximum_owner(stream, "visibility-sets/function",
	    &measurements->visibility_sets_per_function);
	show_maximum_owner(stream, "visibility-entries/set",
	    &measurements->visibility_entries_per_set);
	show_maximum_owner(stream, "target-sets/function",
	    &measurements->target_sets_per_function);
	show_maximum_owner(stream, "target-entries/set",
	    &measurements->target_entries_per_set);
	show_maximum_owner(stream, "alias-sets/function",
	    &measurements->alias_sets_per_function);
	show_maximum_owner(stream, "alias-entries/set",
	    &measurements->alias_entries_per_set);
	show_maximum_owner(stream, "point-states/context",
	    &measurements->point_states_per_context);
	show_maximum_owner(stream, "states/analysis-point",
	    &measurements->states_per_analysis_point);
	show_maximum_owner(stream, "exits/context",
	    &measurements->exits_per_context);
	show_maximum_owner(stream, "continuations/context",
	    &measurements->continuations_per_context);
	show_maximum_owner(stream, "provenance-edges/context",
	    &measurements->provenance_edges_per_context);
	(void) fprintf(stream, "memory semantic-states %zu bytes\n",
	    measurements->semantic_state_bytes);
	(void) fprintf(stream, "memory lock-identities %zu bytes\n",
	    measurements->lock_identity_bytes);
	(void) fprintf(stream, "memory binding-environments %zu bytes\n",
	    measurements->binding_environment_bytes);
	(void) fprintf(stream, "memory lock-sets %zu bytes\n",
	    measurements->lock_set_bytes);
	(void) fprintf(stream, "memory visibility-sets %zu bytes\n",
	    measurements->visibility_set_bytes);
	(void) fprintf(stream, "memory target-sets %zu bytes\n",
	    measurements->target_set_bytes);
	(void) fprintf(stream, "memory alias-sets %zu bytes\n",
	    measurements->alias_set_bytes);
	(void) fprintf(stream, "memory stored-target-demands %zu bytes\n",
	    measurements->stored_target_demand_bytes);
	if (measurements->tracked_access_bytes != 0)
		(void) fprintf(stream, "memory tracked-accesses %zu bytes\n",
		    measurements->tracked_access_bytes);
	if (measurements->member_demand_bytes != 0)
		(void) fprintf(stream, "memory member-demands %zu bytes\n",
		    measurements->member_demand_bytes);
	(void) fprintf(stream, "memory operation-family-profiles %zu bytes\n",
	    measurements->operation_family_profile_bytes);
	(void) fprintf(stream, "memory operation-family-index %zu bytes\n",
	    measurements->operation_family_index_bytes);
	(void) fprintf(stream, "memory contexts %zu bytes\n",
	    measurements->context_bytes);
	(void) fprintf(stream, "memory point-states %zu bytes\n",
	    measurements->point_state_bytes);
	(void) fprintf(stream, "memory exits %zu bytes\n",
	    measurements->exit_bytes);
	(void) fprintf(stream, "memory continuations %zu bytes\n",
	    measurements->continuation_bytes);
	(void) fprintf(stream, "memory provenance-edges %zu bytes\n",
	    measurements->provenance_edge_bytes);
	(void) fprintf(stream, "memory retained-collections %zu bytes\n",
	    retained_collection_bytes(measurements));
}

/*
 * Recover only after ordinary fixed-point work is exhausted.  An exitless
 * recursive dependency cycle otherwise has no first return with which to
 * resume its callers.  Seeding the recursive continuations locally with
 * their unchanged caller states supplies the zero-iteration summary; it does
 * not publish a callee exit or weaken recursion that has a real base path.
 */
static bool
seed_stalled_recursive_calls(struct analysis *analysis)
{
	struct callgraph_iter *iterator;
	struct function_info *function;
	bool seeded = false;
	int error;

	error = callgraph_iter_open(&iterator);
	if (error != 0)
		die("cannot iterate ready callgraph: %s", strerror(error));
	while ((function = callgraph_iter_next(iterator)) != NULL) {
		struct function_context *callee_context;

		for (callee_context = avl_first(&function->contexts.contexts);
		    callee_context != NULL;
		    callee_context = AVL_NEXT(&function->contexts.contexts,
		    callee_context)) {
			struct continuation *continuation;

			if (dependency_exit_count(callee_context) != 0)
				continue;
			for (continuation = dependency_continuation_first(
			    callee_context); continuation != NULL;
			    continuation = dependency_continuation_next(
			    callee_context, continuation)) {
				bool recorded;

				analysis->provenance_visit_generation++;
				if (analysis->provenance_visit_generation == 0)
					die("provenance visit generation exhausted");
				if (!provenance_has_ancestor(
				    continuation->caller_context, callee_context,
				    analysis->provenance_visit_generation))
					continue;
				recorded = record_analysis_point(analysis,
				    continuation->caller_context,
				    continuation->resume_point,
				    continuation->caller_state, false);
				if (recorded)
					seeded = true;
			}
		}
	}
	callgraph_iter_close(iterator);
	return (seeded);
}

static char *
indirect_call_selector(const struct locklint_access *access)
{
	const struct type_member *member;
	const struct ll_type *owner;
	struct symbol *owner_type;
	struct symbol *member_symbol;
	const char *type_name;
	const char *member_name;
	char *selector;
	size_t length;

	member = type_member_lookup_exact(access->member);
	owner = type_member_owner(member);
	owner_type = type_representative(owner);
	member_symbol = member != NULL ? member->representative : NULL;
	if (owner_type == NULL || owner_type->ident == NULL ||
	    member_symbol == NULL || member_symbol->ident == NULL)
		return (NULL);
	type_name = show_ident(owner_type->ident);
	member_name = show_ident(member_symbol->ident);
	length = strlen(type_name) + 2 + strlen(member_name) + 1;
	selector = malloc(length);
	if (selector == NULL)
		die("cannot allocate indirect call selector");
	(void) snprintf(selector, length, "%s::%s", type_name, member_name);
	return (selector);
}

static void
report_unmodeled_indirect_calls(struct analysis *analysis)
{
	struct indirect_call_observation *observation;

	for (observation = avl_first(&analysis->indirect_calls);
	    observation != NULL;
	    observation = AVL_NEXT(&analysis->indirect_calls, observation)) {
		struct expression *call = observation->instruction->call_expr;
		struct locklint_access access;
		char *selector;

		if (!observation->unmodeled || call == NULL ||
		    !locklint_get_access(observation->function->tu, call->fn,
		    &access))
			continue;
		selector = indirect_call_selector(&access);
		if (selector == NULL)
			continue;
		if (observation->modeled) {
			locklint_warning(LOCKLINT_DIAG_UNMODELED_INDIRECT_CALL,
			    call->pos, "indirect call through '%s' may have "
			    "no target or calling contract", selector);
		} else {
			locklint_warning(LOCKLINT_DIAG_UNMODELED_INDIRECT_CALL,
			    call->pos, "indirect call through '%s' has no "
			    "target or calling contract", selector);
		}
		locklint_info(call->pos, "use 'declare targets %s "
		    "FUNCTION...' when the target function is known",
		    selector);
		locklint_info(call->pos, "use 'declare contract %s "
		    "no-lock-effects' for analysis-specific policy",
		    selector);
		locklint_info(call->pos, "add '_NOTE(DECLARE_CONTRACT(%s, "
		    "NO_LOCK_EFFECTS))' for stable interface policy",
		    selector);
		free(selector);
	}
}

static void
free_indirect_call_observations(struct analysis *analysis)
{
	struct indirect_call_observation *observation;
	void *cookie = NULL;

	while ((observation = avl_destroy_nodes(&analysis->indirect_calls,
	    &cookie)) != NULL)
		free(observation);
	avl_destroy(&analysis->indirect_calls);
}

/*
 * Drain all scheduled point states, including recursive calls that become
 * seedable only after the preceding work reaches a fixed point.
 */
static void
run_fixed_point(struct analysis *analysis)
{
	struct point_state *point_state;

	do {
		while ((point_state =
		    worklist_point_state_dequeue(&analysis->worklist)) != NULL)
			process_point(analysis, point_state);
	} while (seed_stalled_recursive_calls(analysis));
}

void
analysis_run(struct lock_identity_collection *lock_identities, bool check_locks,
    FILE *stream, FILE *protection_state_stream)
{
	struct protection_audit_result *audit =
	    protection_audit_is_enabled() ?
	    protection_audit_result_create() : NULL;
	struct analysis analysis = {
		.lock_identities = lock_identities,
		.check_locks = check_locks,
		.protection_state_stream = protection_state_stream
	};

	worklist_create(&analysis.worklist);
	avl_create(&analysis.indirect_calls, compare_indirect_call_observation,
	    sizeof (struct indirect_call_observation),
	    offsetof(struct indirect_call_observation, by_instruction));
	timing_begin(TIMING_FIXED_POINT);
	collect_assumed_regions();
	collect_function_demands();
	operation_family_index_build(&analysis.operation_families);
	seed_initial_contexts(&analysis);
	run_fixed_point(&analysis);
	seed_fallback_contract_contexts(&analysis);
	run_fixed_point(&analysis);
	timing_end(TIMING_FIXED_POINT);
	if (check_locks) {
		report_unmodeled_indirect_calls(&analysis);
		diagnose_function_contracts(&analysis);
		timing_begin(TIMING_DIAG_DECLARED_EFFECTS);
		diagnose_declared_lock_effects(&analysis);
		timing_end(TIMING_DIAG_DECLARED_EFFECTS);
		timing_begin(TIMING_DIAG_LOCK_TRANSITIONS);
		diagnose_lock_transitions(&analysis);
		diagnose_wait_exemptions(&analysis);
		timing_end(TIMING_DIAG_LOCK_TRANSITIONS);
		timing_begin(TIMING_DIAG_DECLARED_ORDER);
		diagnose_acquisition_order_and_waits(&analysis);
		timing_end(TIMING_DIAG_DECLARED_ORDER);
		timing_begin(TIMING_DIAG_LOCK_ASSERTIONS);
		diagnose_lock_assertions(&analysis);
		diagnose_no_locks_held_assertions();
		timing_end(TIMING_DIAG_LOCK_ASSERTIONS);
		timing_begin(TIMING_DIAG_COMPETITION_UNDERFLOW);
		diagnose_competition_underflow();
		timing_end(TIMING_DIAG_COMPETITION_UNDERFLOW);
		timing_begin(TIMING_DIAG_COMPETITION_EFFECTS);
		diagnose_declared_competition_effects();
		timing_end(TIMING_DIAG_COMPETITION_EFFECTS);
		timing_begin(TIMING_DIAG_COMPETITION_ASSERTIONS);
		diagnose_competition_assertions();
		timing_end(TIMING_DIAG_COMPETITION_ASSERTIONS);
	}
	if (protection_state_stream != NULL) {
		(void) fprintf(protection_state_stream,
		    "#### dump-protection-states ####\n");
	}
	/*
	 * Run the protected-access pass for checks or its requested state dump.
	 */
	if (check_locks || protection_state_stream != NULL || audit != NULL) {
		timing_begin(TIMING_DIAG_PROTECTED_ACCESSES);
		process_post_fixed_accesses(&analysis,
		    check_locks || protection_state_stream != NULL, audit);
		timing_end(TIMING_DIAG_PROTECTED_ACCESSES);
	}
	if (audit != NULL) {
		protection_audit_result_render(audit);
		protection_audit_result_free(audit);
	}
	if (check_locks) {
		timing_begin(TIMING_DIAG_ASSUMED_CALLS);
		diagnose_assumed_calls(&analysis);
		diagnose_invalid_assumed_regions();
		timing_end(TIMING_DIAG_ASSUMED_CALLS);
		timing_begin(TIMING_DIAG_LOCKS_ON_RETURN);
		diagnose_locks_on_return(&analysis);
		timing_end(TIMING_DIAG_LOCKS_ON_RETURN);
	}
	if (stream != NULL) {
		timing_begin(TIMING_MEASUREMENT);
		(void) fprintf(stream, "#### dump-contexts ####\n");
		analysis.measurements.lock_identities =
		    lock_identity_count(analysis.lock_identities);
		measure_lock_identities(&analysis);
		memory_add(&analysis.measurements.lock_identity_bytes,
		    analysis.measurements.lock_identities,
		    sizeof (struct lock_identity));
		measure_collections(&analysis);
		show_counts(stream, &analysis);
		timing_end(TIMING_MEASUREMENT);
	}
	operation_family_index_free(&analysis.operation_families);
	free_indirect_call_observations(&analysis);
}
