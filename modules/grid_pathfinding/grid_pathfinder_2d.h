/**************************************************************************/
/*  grid_pathfinder_2d.h                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#pragma once

#include "core/math/math_defs.h"
#include "core/object/ref_counted.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/variant/type_info.h"
#include "core/variant/variant.h"

// A bounded tile-grid pathfinder with per-edge barriers, byte-coded cell costs,
// destination-only cells and a node budget whose exhaustion is distinguishable
// from a provably unreachable goal.
//
// Searching is deterministic: identical inputs always yield the identical cell
// sequence, down to the ordering of equal-cost candidates. Callers that must
// agree with another implementation of the same search depend on that, so the
// neighbor order, the heap's tie-breaking and the order of the per-neighbor
// rejection tests are part of this class's contract rather than incidental.
class GridPathfinder2D : public RefCounted {
	GDCLASS(GridPathfinder2D, RefCounted);

public:
	enum SearchOutcome {
		OUTCOME_NOT_RUN,
		OUTCOME_FOUND,
		OUTCOME_UNREACHABLE,
		OUTCOME_BUDGET_EXCEEDED,
	};

	// Barrier bits as the API reports them, one per side of a cell. The values
	// are `1 << Side`, so they can be combined with Godot's own `Side` enum.
	enum SideBarrier {
		BARRIER_NONE = 0,
		BARRIER_LEFT = 1 << SIDE_LEFT,
		BARRIER_TOP = 1 << SIDE_TOP,
		BARRIER_RIGHT = 1 << SIDE_RIGHT,
		BARRIER_BOTTOM = 1 << SIDE_BOTTOM,
	};

private:
	// The cost a cell whose code is 0 resolves to, and the value `min_step_cost`
	// falls back to when the region holds no traversable terrain at all. A code
	// of 0 means "no cost authored" rather than "free", so it must not resolve
	// to zero: a zero-cost step would make the heuristic the only thing ordering
	// the search.
	static constexpr double DEFAULT_CELL_COST = 1.0;

	// Side length of one node-scratch block. Search state is allocated in blocks
	// of BLOCK_SIDE x BLOCK_SIDE cells so that a search bounded by a node budget
	// touches storage proportional to the budget rather than to the region.
	static constexpr int32_t BLOCK_SIDE = 16;
	static constexpr int32_t BLOCK_CELLS = BLOCK_SIDE * BLOCK_SIDE;

	// Scratch retention caps. Beyond these an idle pathfinder releases storage
	// rather than pooling it; larger searches still run in full, they just do
	// not keep their scratch afterwards.
	static constexpr uint32_t MAX_RETAINED_BLOCKS = 256; // ~1 MiB of nodes.
	static constexpr uint32_t MAX_RETAINED_HEAP_ENTRIES = 2048; // ~32 KiB.
	static constexpr uint32_t MAX_RETAINED_DIRECTORY_SLOTS = 32768; // ~256 KiB of pointers.

	// Per-cell search state. Kept at 16 bytes: the parent is a flat cell index
	// rather than a coordinate pair, which is what lets one node stay in a
	// single cache-friendly word pair.
	struct Node {
		double cost_from_start = 0.0;
		int32_t parent = -1;
		bool open = false;
		bool closed = false;
	};

	struct NodeBlock {
		Node nodes[BLOCK_CELLS];
	};

	struct HeapEntry {
		int32_t flat_index = 0;
		double estimate = 0.0;
	};

	// Geometry.
	Rect2i region;

	// Cost layer.
	int32_t cost_denominator = 10;
	PackedByteArray solid_codes;
	LocalVector<uint8_t> cost_codes;
	double cost_table[256] = {};
	bool solid_table[256] = {};
	// How many cells currently carry each code. Lets `min_step_cost` be
	// recovered in 256 steps after any edit, so a windowed ingest never rescans
	// the region to restore the heuristic's lower bound.
	uint32_t code_histogram[256] = {};
	mutable double min_step_cost = DEFAULT_CELL_COST;
	mutable bool min_step_cost_dirty = true;

	// Edge-barrier layer. Masks are stored in the canonical `1 << Side`
	// encoding; `barrier_remap` translates a project's own wire encoding into it
	// on ingest, so a caller never pays a per-cell translation pass.
	PackedByteArray blocked_side_bits;
	LocalVector<uint8_t> barrier_masks;
	uint8_t barrier_remap[256] = {};

	// Traversability layer, one bit per cell, set meaning traversable.
	LocalVector<uint64_t> traversable_words;

	// Reachability. The labeling is derived state: it is rebuilt from the
	// solidity and barrier layers on the first query after either of them
	// changes, and never serialized or persisted. Exactly one of the two label
	// vectors holds it once built.
	//
	// A label is tried in 16 bits first. A floor's components are counted in
	// handfuls, but the labeling is sized by the region and held for the
	// object's lifetime, so the width of one element is 2 against 4 bytes per
	// cell of resident memory. The narrow pass gives up rather than wrapping: a
	// wrapped label would merge two unconnected regions and make `is_reachable`
	// answer yes across a wall, which is the one answer it must never get wrong.
	struct ComponentRun {
		int32_t left = 0;
		int32_t right = 0;
	};
	static constexpr int32_t NO_COMPONENT = 0;
	static constexpr int32_t MAX_NARROW_COMPONENT_LABEL = 0xFFFF;
	static constexpr int32_t MAX_COMPONENT_LABEL = INT32_MAX;
	mutable LocalVector<uint16_t> narrow_components;
	mutable LocalVector<int32_t> wide_components;
	mutable LocalVector<ComponentRun> component_frontier;
	mutable bool components_stale = true;

	// Searching.
	int32_t node_budget = 0;
	SearchOutcome last_search_outcome = OUTCOME_NOT_RUN;
	int64_t last_nodes_expanded = 0;
	int64_t total_searches = 0;
	int64_t total_nodes_expanded = 0;
	int64_t total_budget_exceeded = 0;
	bool searching = false;

	// Search scratch, persistent across searches.
	LocalVector<NodeBlock *> block_directory;
	LocalVector<int32_t> used_blocks;
	LocalVector<NodeBlock *> free_blocks;
	LocalVector<HeapEntry> open_heap;
	HashSet<int32_t> blocked_lookup;
	int32_t block_stride = 0;

	// Internal routines.
	void _resize_layers();
	void _rebuild_cost_tables();
	void _rebuild_barrier_remap();
	void _rebuild_histogram();
	double _resolve_min_step_cost() const;
	_FORCE_INLINE_ double _min_step_cost() const {
		if (unlikely(min_step_cost_dirty)) {
			min_step_cost = _resolve_min_step_cost();
			min_step_cost_dirty = false;
		}
		return min_step_cost;
	}

	_FORCE_INLINE_ int32_t _to_flat_index(const Vector2i &p_point) const {
		return (p_point.y - region.position.y) * region.size.x + (p_point.x - region.position.x);
	}

	_FORCE_INLINE_ Vector2i _from_flat_index(int32_t p_index) const {
		return Vector2i(region.position.x + p_index % region.size.x, region.position.y + p_index / region.size.x);
	}

	_FORCE_INLINE_ void _write_cost_code(int32_t p_flat_index, uint8_t p_code) {
		uint8_t &slot = cost_codes[p_flat_index];
		if (slot == p_code) {
			return;
		}
		// Only a change that crosses the solidity boundary can alter which cells
		// are connected to which. Retuning what a cell costs to walk does not, so
		// a window of pure cost edits must not throw the labeling away.
		if (solid_table[slot] != solid_table[p_code]) {
			_invalidate_components();
		}
		code_histogram[slot]--;
		code_histogram[p_code]++;
		slot = p_code;
		min_step_cost_dirty = true;
	}

	_FORCE_INLINE_ void _write_barrier_mask(int32_t p_flat_index, uint8_t p_mask) {
		uint8_t &slot = barrier_masks[p_flat_index];
		if (slot == p_mask) {
			return;
		}
		slot = p_mask;
		_invalidate_components();
	}

	_FORCE_INLINE_ bool _is_traversable_unchecked(int32_t p_flat_index) const {
		return traversable_words[p_flat_index >> 6] & (uint64_t(1) << (p_flat_index & 63));
	}

	_FORCE_INLINE_ void _set_traversable_unchecked(int32_t p_flat_index, bool p_traversable) {
		const uint64_t bit = uint64_t(1) << (p_flat_index & 63);
		if (p_traversable) {
			traversable_words[p_flat_index >> 6] |= bit;
		} else {
			traversable_words[p_flat_index >> 6] &= ~bit;
		}
	}

	// True when a step from the cell at `p_from_index` to the orthogonally
	// adjacent cell at `p_to_index` crosses a barrier. Both cells are consulted:
	// either one carrying the shared edge is enough to block the step.
	_FORCE_INLINE_ bool _is_crossing_blocked(int32_t p_from_index, int32_t p_to_index, int p_side, int p_opposite_side) const {
		return (barrier_masks[p_from_index] & (1 << p_side)) || (barrier_masks[p_to_index] & (1 << p_opposite_side));
	}

	// Attaches a node's block on first touch. The coordinate form exists because
	// the neighbor loop already holds both, and recovering them from a flat index
	// costs two integer divisions by a width the compiler cannot see.
	Node *_acquire_node_at(int32_t p_x, int32_t p_y);
	Node *_acquire_node(int32_t p_flat_index);
	void _release_scratch();
	void _heap_push(HeapEntry p_entry);
	HeapEntry _heap_pop();

	PackedVector2Array _search(const Vector2i &p_from, const Vector2i &p_to, const PackedVector2Array *p_blocked_cells);
	void _expand_neighbors(int32_t p_current_index, int32_t p_goal_index, const Vector2i &p_goal_local, double p_current_cost, bool p_has_blocked);

	bool _validate_window(const Rect2i &p_window, int64_t p_length, const char *p_what) const;

	_FORCE_INLINE_ void _invalidate_components() { components_stale = true; }
	void _ensure_components() const;
	template <typename Label>
	bool _flood_components(LocalVector<Label> &r_labels, int32_t p_max_label) const;
	_FORCE_INLINE_ int32_t _component_at(int32_t p_flat_index) const {
		if (!narrow_components.is_empty()) {
			return narrow_components[p_flat_index];
		}
		return wide_components[p_flat_index];
	}

protected:
	static void _bind_methods();

public:
	// Geometry.
	void set_region(const Rect2i &p_region);
	Rect2i get_region() const;
	Vector2i get_size() const;
	bool is_in_bounds(const Vector2i &p_point) const;

	// Cost layer.
	void set_cost_denominator(int32_t p_denominator);
	int32_t get_cost_denominator() const;

	void set_solid_codes(const PackedByteArray &p_codes);
	PackedByteArray get_solid_codes() const;

	void set_cost_codes(const PackedByteArray &p_codes);
	PackedByteArray get_cost_codes() const;
	void update_cost_codes(const Rect2i &p_window, const PackedByteArray &p_codes);

	void set_point_cost_code(const Vector2i &p_point, int p_code);
	int get_point_cost_code(const Vector2i &p_point) const;
	double get_point_cost(const Vector2i &p_point) const;
	bool is_point_solid(const Vector2i &p_point) const;

	// Edge-barrier layer.
	void set_blocked_side_bits(const PackedByteArray &p_bits);
	PackedByteArray get_blocked_side_bits() const;

	void set_blocked_sides(const PackedByteArray &p_masks);
	PackedByteArray get_blocked_sides() const;
	void update_blocked_sides(const Rect2i &p_window, const PackedByteArray &p_masks);

	void set_point_blocked_sides(const Vector2i &p_point, BitField<SideBarrier> p_sides);
	BitField<SideBarrier> get_point_blocked_sides(const Vector2i &p_point) const;

	// Traversability layer.
	void set_point_traversable(const Vector2i &p_point, bool p_traversable);
	bool is_point_traversable(const Vector2i &p_point) const;
	void update_traversable(const Rect2i &p_window, const PackedByteArray &p_flags);

	// Searching.
	void set_node_budget(int32_t p_budget);
	int32_t get_node_budget() const;

	PackedVector2Array get_point_path(const Vector2i &p_from, const Vector2i &p_to);
	PackedVector2Array get_point_path_avoiding(const Vector2i &p_from, const Vector2i &p_to, const PackedVector2Array &p_blocked_cells);

	// Reachability.
	int32_t get_point_component(const Vector2i &p_point) const;
	bool is_reachable(const Vector2i &p_from, const Vector2i &p_to) const;

	SearchOutcome get_last_search_outcome() const;
	int64_t get_last_nodes_expanded() const;
	int64_t get_total_searches() const;
	int64_t get_total_nodes_expanded() const;
	int64_t get_total_budget_exceeded() const;
	void reset_statistics();

	void clear();

	GridPathfinder2D();
	~GridPathfinder2D();
};

VARIANT_ENUM_CAST(GridPathfinder2D::SearchOutcome);
VARIANT_BITFIELD_CAST(GridPathfinder2D::SideBarrier);
