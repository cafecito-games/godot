/**************************************************************************/
/*  grid_pathfinder_2d.cpp                                                */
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

#include "grid_pathfinder_2d.h"

#include "core/math/math_funcs.h"
#include "core/object/class_db.h"
#include "core/string/ustring.h"

// Neighbor deltas, and the side of the current cell each one crosses. The
// order is part of the search contract: changing it changes which of several
// equally short routes is returned.
static constexpr int32_t NEIGHBOR_OFFSETS[4][2] = {
	{ 0, -1 }, // Up.
	{ 0, 1 }, // Down.
	{ -1, 0 }, // Left.
	{ 1, 0 }, // Right.
};
static constexpr int NEIGHBOR_SIDES[4] = { SIDE_TOP, SIDE_BOTTOM, SIDE_LEFT, SIDE_RIGHT };
static constexpr int NEIGHBOR_OPPOSITE_SIDES[4] = { SIDE_BOTTOM, SIDE_TOP, SIDE_RIGHT, SIDE_LEFT };

GridPathfinder2D::GridPathfinder2D() {
	solid_codes.push_back(0);
	blocked_side_bits.resize(4);
	{
		uint8_t *bits = blocked_side_bits.ptrw();
		bits[0] = 1 << SIDE_LEFT;
		bits[1] = 1 << SIDE_TOP;
		bits[2] = 1 << SIDE_RIGHT;
		bits[3] = 1 << SIDE_BOTTOM;
	}
	_rebuild_cost_tables();
	_rebuild_barrier_remap();
}

GridPathfinder2D::~GridPathfinder2D() {
	_release_scratch();
	for (NodeBlock *block : free_blocks) {
		memdelete(block);
	}
	free_blocks.reset();
}

// Geometry.

void GridPathfinder2D::set_region(const Rect2i &p_region) {
	ERR_FAIL_COND_MSG(p_region.size.x < 0 || p_region.size.y < 0, "The region's size cannot be negative.");
	// Cells are addressed by a 32-bit flat index throughout, so refuse a region
	// that would not fit rather than wrap around silently.
	ERR_FAIL_COND_MSG(int64_t(p_region.size.x) * int64_t(p_region.size.y) > int64_t(INT32_MAX),
			vformat("A region of %s holds more cells than can be addressed.", p_region.size));
	// Reassigning the region always reallocates and resets the layers, even to
	// the same rectangle: the contract is that afterwards the grid holds
	// nothing, and a caller that wants its data kept should not be setting it.
	region = p_region;
	_resize_layers();
}

Rect2i GridPathfinder2D::get_region() const {
	return region;
}

Vector2i GridPathfinder2D::get_size() const {
	return region.size;
}

bool GridPathfinder2D::is_in_bounds(const Vector2i &p_point) const {
	return p_point.x >= region.position.x && p_point.y >= region.position.y &&
			p_point.x < region.position.x + region.size.x && p_point.y < region.position.y + region.size.y;
}

void GridPathfinder2D::clear() {
	set_region(Rect2i());
}

// Internal: storage and tables.

void GridPathfinder2D::_resize_layers() {
	// A search in flight owns the scratch, and the directory is about to be
	// resized under it.
	_release_scratch();

	const int64_t cells = int64_t(region.size.x) * int64_t(region.size.y);

	cost_codes.clear();
	cost_codes.resize_initialized(cells);
	barrier_masks.clear();
	barrier_masks.resize_initialized(cells);

	// One bit per cell, defaulting to traversable.
	traversable_words.clear();
	traversable_words.resize_initialized((cells + 63) / 64);
	for (uint32_t i = 0; i < traversable_words.size(); i++) {
		traversable_words[i] = ~uint64_t(0);
	}

	// The node-scratch directory is sized by the region and stays resident with
	// it, rather than being rebuilt per search: it is one pointer per 256 cells,
	// so even a 2000x2000 region spends under 128 KiB on it. The caps in
	// `_release_scratch` apply to the storage that actually grows with a
	// search — the blocks themselves, the open heap and the used-block list.
	block_directory.clear();
	if (cells > 0) {
		block_stride = (region.size.x - 1) / BLOCK_SIDE + 1;
		block_directory.resize_initialized(int64_t(block_stride) * ((region.size.y - 1) / BLOCK_SIDE + 1));
	} else {
		block_stride = 0;
	}

	_rebuild_histogram();
}

void GridPathfinder2D::_rebuild_cost_tables() {
	// Code 0 is "no cost authored", not "free"; see DEFAULT_CELL_COST.
	cost_table[0] = DEFAULT_CELL_COST;
	for (int code = 1; code < 256; code++) {
		cost_table[code] = double(code) / double(cost_denominator);
	}
	for (int code = 0; code < 256; code++) {
		solid_table[code] = false;
	}
	for (int i = 0; i < solid_codes.size(); i++) {
		solid_table[solid_codes[i]] = true;
	}
	min_step_cost_dirty = true;
	// Which codes mean impassable decides which cells are connected.
	_invalidate_components();
}

void GridPathfinder2D::_rebuild_barrier_remap() {
	const uint8_t *bits = blocked_side_bits.ptr();
	for (int value = 0; value < 256; value++) {
		uint8_t canonical = 0;
		for (int side = 0; side < 4; side++) {
			if (value & bits[side]) {
				canonical |= 1 << side;
			}
		}
		barrier_remap[value] = canonical;
	}
}

void GridPathfinder2D::_rebuild_histogram() {
	for (int code = 0; code < 256; code++) {
		code_histogram[code] = 0;
	}
	for (uint32_t i = 0; i < cost_codes.size(); i++) {
		code_histogram[cost_codes[i]]++;
	}
	min_step_cost_dirty = true;
	_invalidate_components();
}

double GridPathfinder2D::_resolve_min_step_cost() const {
	// The cheapest resolved cost among the region's non-solid cells, recovered
	// from the per-code census so no edit has to rescan the region. Keeping it a
	// true lower bound is what keeps the heuristic admissible.
	bool found = false;
	double cheapest = DEFAULT_CELL_COST;
	for (int code = 0; code < 256; code++) {
		if (code_histogram[code] == 0 || solid_table[code]) {
			continue;
		}
		if (!found || cost_table[code] < cheapest) {
			cheapest = cost_table[code];
			found = true;
		}
	}
	return found ? cheapest : DEFAULT_CELL_COST;
}

bool GridPathfinder2D::_validate_window(const Rect2i &p_window, int64_t p_length, const char *p_what) const {
	ERR_FAIL_COND_V_MSG(p_window.size.x < 0 || p_window.size.y < 0, false,
			vformat("The %s window's size cannot be negative.", p_what));
	ERR_FAIL_COND_V_MSG(
			p_window.position.x < region.position.x || p_window.position.y < region.position.y ||
					p_window.position.x + p_window.size.x > region.position.x + region.size.x ||
					p_window.position.y + p_window.size.y > region.position.y + region.size.y,
			false,
			vformat("The %s window %s does not fit inside the region %s.", p_what, p_window, region));
	const int64_t expected = int64_t(p_window.size.x) * int64_t(p_window.size.y);
	ERR_FAIL_COND_V_MSG(p_length != expected, false,
			vformat("Expected %d %s for the window %s, got %d.", expected, p_what, p_window, p_length));
	return true;
}

// Cost layer.

void GridPathfinder2D::set_cost_denominator(int32_t p_denominator) {
	ERR_FAIL_COND_MSG(p_denominator < 1, "The cost denominator must be at least 1.");
	if (cost_denominator == p_denominator) {
		return;
	}
	cost_denominator = p_denominator;
	_rebuild_cost_tables();
}

int32_t GridPathfinder2D::get_cost_denominator() const {
	return cost_denominator;
}

void GridPathfinder2D::set_solid_codes(const PackedByteArray &p_codes) {
	solid_codes = p_codes;
	_rebuild_cost_tables();
}

PackedByteArray GridPathfinder2D::get_solid_codes() const {
	return solid_codes;
}

void GridPathfinder2D::set_cost_codes(const PackedByteArray &p_codes) {
	const int64_t cells = int64_t(region.size.x) * int64_t(region.size.y);
	ERR_FAIL_COND_MSG(p_codes.size() != cells,
			vformat("Expected %d cost codes for the region %s, got %d.", cells, region, p_codes.size()));
	const uint8_t *source = p_codes.ptr();
	for (int64_t i = 0; i < cells; i++) {
		cost_codes[i] = source[i];
	}
	_rebuild_histogram();
}

PackedByteArray GridPathfinder2D::get_cost_codes() const {
	PackedByteArray codes;
	codes.resize(cost_codes.size());
	uint8_t *target = codes.ptrw();
	for (uint32_t i = 0; i < cost_codes.size(); i++) {
		target[i] = cost_codes[i];
	}
	return codes;
}

void GridPathfinder2D::update_cost_codes(const Rect2i &p_window, const PackedByteArray &p_codes) {
	if (!_validate_window(p_window, p_codes.size(), "cost codes")) {
		return;
	}
	const uint8_t *source = p_codes.ptr();
	const int32_t origin_x = p_window.position.x - region.position.x;
	const int32_t origin_y = p_window.position.y - region.position.y;
	for (int32_t y = 0; y < p_window.size.y; y++) {
		const int32_t row_base = (origin_y + y) * region.size.x + origin_x;
		const int32_t source_base = y * p_window.size.x;
		for (int32_t x = 0; x < p_window.size.x; x++) {
			_write_cost_code(row_base + x, source[source_base + x]);
		}
	}
}

void GridPathfinder2D::set_point_cost_code(const Vector2i &p_point, int p_code) {
	ERR_FAIL_COND_MSG(!is_in_bounds(p_point), vformat("The point %s is out of the region %s.", p_point, region));
	ERR_FAIL_INDEX_MSG(p_code, 256, "A cost code must fit in one byte.");
	_write_cost_code(_to_flat_index(p_point), uint8_t(p_code));
}

int GridPathfinder2D::get_point_cost_code(const Vector2i &p_point) const {
	ERR_FAIL_COND_V_MSG(!is_in_bounds(p_point), 0, vformat("The point %s is out of the region %s.", p_point, region));
	return cost_codes[_to_flat_index(p_point)];
}

double GridPathfinder2D::get_point_cost(const Vector2i &p_point) const {
	if (!is_in_bounds(p_point)) {
		return DEFAULT_CELL_COST;
	}
	const uint8_t code = cost_codes[_to_flat_index(p_point)];
	// A solid cell is never stepped on, so it has no meaningful traversal cost;
	// `get_point_cost_code` still reports what is stored there.
	return solid_table[code] ? DEFAULT_CELL_COST : cost_table[code];
}

bool GridPathfinder2D::is_point_solid(const Vector2i &p_point) const {
	if (!is_in_bounds(p_point)) {
		return true;
	}
	return solid_table[cost_codes[_to_flat_index(p_point)]];
}

// Edge-barrier layer.

void GridPathfinder2D::set_blocked_side_bits(const PackedByteArray &p_bits) {
	ERR_FAIL_COND_MSG(p_bits.size() != 4, "Exactly four side bits are required, naming left, top, right and bottom in that order.");
	for (int i = 0; i < 4; i++) {
		const uint8_t bit = p_bits[i];
		ERR_FAIL_COND_MSG(bit == 0, vformat("Side bit %d is zero; each side needs a bit of its own.", i));
		ERR_FAIL_COND_MSG((bit & (bit - 1)) != 0, vformat("Side bit %d (%d) sets more than one bit.", i, bit));
		for (int other = 0; other < i; other++) {
			ERR_FAIL_COND_MSG(p_bits[other] == bit, vformat("Side bits %d and %d are both %d; each side needs a bit of its own.", other, i, bit));
		}
	}
	blocked_side_bits = p_bits;
	_rebuild_barrier_remap();
}

PackedByteArray GridPathfinder2D::get_blocked_side_bits() const {
	return blocked_side_bits;
}

void GridPathfinder2D::set_blocked_sides(const PackedByteArray &p_masks) {
	const int64_t cells = int64_t(region.size.x) * int64_t(region.size.y);
	ERR_FAIL_COND_MSG(p_masks.size() != cells,
			vformat("Expected %d barrier masks for the region %s, got %d.", cells, region, p_masks.size()));
	const uint8_t *source = p_masks.ptr();
	for (int64_t i = 0; i < cells; i++) {
		_write_barrier_mask(i, barrier_remap[source[i]]);
	}
}

PackedByteArray GridPathfinder2D::get_blocked_sides() const {
	PackedByteArray masks;
	masks.resize(barrier_masks.size());
	uint8_t *target = masks.ptrw();
	for (uint32_t i = 0; i < barrier_masks.size(); i++) {
		target[i] = barrier_masks[i];
	}
	return masks;
}

void GridPathfinder2D::update_blocked_sides(const Rect2i &p_window, const PackedByteArray &p_masks) {
	if (!_validate_window(p_window, p_masks.size(), "barrier masks")) {
		return;
	}
	const uint8_t *source = p_masks.ptr();
	const int32_t origin_x = p_window.position.x - region.position.x;
	const int32_t origin_y = p_window.position.y - region.position.y;
	for (int32_t y = 0; y < p_window.size.y; y++) {
		const int32_t row_base = (origin_y + y) * region.size.x + origin_x;
		const int32_t source_base = y * p_window.size.x;
		for (int32_t x = 0; x < p_window.size.x; x++) {
			_write_barrier_mask(row_base + x, barrier_remap[source[source_base + x]]);
		}
	}
}

void GridPathfinder2D::set_point_blocked_sides(const Vector2i &p_point, BitField<SideBarrier> p_sides) {
	ERR_FAIL_COND_MSG(!is_in_bounds(p_point), vformat("The point %s is out of the region %s.", p_point, region));
	_write_barrier_mask(_to_flat_index(p_point), uint8_t(p_sides.operator int64_t() & 0xF));
}

BitField<GridPathfinder2D::SideBarrier> GridPathfinder2D::get_point_blocked_sides(const Vector2i &p_point) const {
	ERR_FAIL_COND_V_MSG(!is_in_bounds(p_point), BARRIER_NONE, vformat("The point %s is out of the region %s.", p_point, region));
	return barrier_masks[_to_flat_index(p_point)];
}

// Traversability layer.

void GridPathfinder2D::set_point_traversable(const Vector2i &p_point, bool p_traversable) {
	ERR_FAIL_COND_MSG(!is_in_bounds(p_point), vformat("The point %s is out of the region %s.", p_point, region));
	_set_traversable_unchecked(_to_flat_index(p_point), p_traversable);
}

bool GridPathfinder2D::is_point_traversable(const Vector2i &p_point) const {
	ERR_FAIL_COND_V_MSG(!is_in_bounds(p_point), false, vformat("The point %s is out of the region %s.", p_point, region));
	return _is_traversable_unchecked(_to_flat_index(p_point));
}

void GridPathfinder2D::update_traversable(const Rect2i &p_window, const PackedByteArray &p_flags) {
	if (!_validate_window(p_window, p_flags.size(), "traversability flags")) {
		return;
	}
	const uint8_t *source = p_flags.ptr();
	const int32_t origin_x = p_window.position.x - region.position.x;
	const int32_t origin_y = p_window.position.y - region.position.y;
	for (int32_t y = 0; y < p_window.size.y; y++) {
		const int32_t row_base = (origin_y + y) * region.size.x + origin_x;
		const int32_t source_base = y * p_window.size.x;
		for (int32_t x = 0; x < p_window.size.x; x++) {
			_set_traversable_unchecked(row_base + x, source[source_base + x] != 0);
		}
	}
}

// Search scratch.

GridPathfinder2D::Node *GridPathfinder2D::_acquire_node(int32_t p_flat_index) {
	return _acquire_node_at(p_flat_index % region.size.x, p_flat_index / region.size.x);
}

GridPathfinder2D::Node *GridPathfinder2D::_acquire_node_at(int32_t p_x, int32_t p_y) {
	const int32_t x = p_x;
	const int32_t y = p_y;
	const int32_t slot = (y / BLOCK_SIDE) * block_stride + (x / BLOCK_SIDE);
	NodeBlock *block = block_directory[slot];
	if (block == nullptr) {
		if (!free_blocks.is_empty()) {
			block = free_blocks[free_blocks.size() - 1];
			free_blocks.resize(free_blocks.size() - 1);
		} else {
			block = memnew(NodeBlock);
		}
		block_directory[slot] = block;
		used_blocks.push_back(slot);
	}
	return &block->nodes[(y % BLOCK_SIDE) * BLOCK_SIDE + (x % BLOCK_SIDE)];
}

void GridPathfinder2D::_release_scratch() {
	if (open_heap.get_capacity() > MAX_RETAINED_HEAP_ENTRIES) {
		open_heap.reset();
	} else {
		open_heap.clear();
	}

	for (const int32_t slot : used_blocks) {
		NodeBlock *block = block_directory[slot];
		block_directory[slot] = nullptr;
		if (free_blocks.size() < MAX_RETAINED_BLOCKS) {
			for (int32_t cell = 0; cell < BLOCK_CELLS; cell++) {
				block->nodes[cell] = Node();
			}
			free_blocks.push_back(block);
		} else {
			memdelete(block);
		}
	}

	if (used_blocks.get_capacity() > MAX_RETAINED_DIRECTORY_SLOTS) {
		used_blocks.reset();
	} else {
		used_blocks.clear();
	}

	blocked_lookup.clear();
}

// The open set is a binary min-heap on estimated total cost. Both sift loops
// move the travelling entry into place once instead of swapping at every level,
// and both compare with a strict `<` so that equal estimates keep the
// left-child preference. Equal estimates are the common case on a tile grid,
// and their relative order decides both which route comes back and whether a
// node budget runs out, so this ordering is part of the search contract.
void GridPathfinder2D::_heap_push(HeapEntry p_entry) {
	open_heap.push_back(p_entry);
	uint32_t i = open_heap.size() - 1;
	while (i > 0) {
		const uint32_t parent = (i - 1) / 2;
		if (!(p_entry.estimate < open_heap[parent].estimate)) {
			break;
		}
		open_heap[i] = open_heap[parent];
		i = parent;
	}
	open_heap[i] = p_entry;
}

GridPathfinder2D::HeapEntry GridPathfinder2D::_heap_pop() {
	const HeapEntry first = open_heap[0];
	const uint32_t n = open_heap.size() - 1;
	const HeapEntry last = open_heap[n];
	uint32_t i = 0;
	while (i < n / 2) {
		uint32_t child = 2 * i + 1;
		if (child + 1 < n && open_heap[child + 1].estimate < open_heap[child].estimate) {
			child++;
		}
		if (!(open_heap[child].estimate < last.estimate)) {
			break;
		}
		open_heap[i] = open_heap[child];
		i = child;
	}
	open_heap[i] = last;
	open_heap.resize(n);
	return first;
}

// Searching.

void GridPathfinder2D::set_node_budget(int32_t p_budget) {
	ERR_FAIL_COND_MSG(p_budget < 0, "The node budget cannot be negative; use 0 for an unlimited search.");
	node_budget = p_budget;
}

int32_t GridPathfinder2D::get_node_budget() const {
	return node_budget;
}

void GridPathfinder2D::_expand_neighbors(int32_t p_current_index, int32_t p_goal_index, const Vector2i &p_goal_local, double p_current_cost, bool p_has_blocked) {
	const int32_t width = region.size.x;
	const int32_t height = region.size.y;
	const int32_t current_x = p_current_index % width;
	const int32_t current_y = p_current_index / width;
	const double step_floor = _min_step_cost();

	// The checks below run in a fixed order and each one bails out on its own,
	// because a later check must never reject a neighbor an earlier one would
	// have admitted differently.
	for (int i = 0; i < 4; i++) {
		const int32_t neighbor_x = current_x + NEIGHBOR_OFFSETS[i][0];
		const int32_t neighbor_y = current_y + NEIGHBOR_OFFSETS[i][1];
		if (neighbor_x < 0 || neighbor_y < 0 || neighbor_x >= width || neighbor_y >= height) {
			continue;
		}

		const int32_t neighbor_index = neighbor_y * width + neighbor_x;
		const uint8_t neighbor_code = cost_codes[neighbor_index];
		if (solid_table[neighbor_code]) {
			continue;
		}

		// A cell that is not traversable may still be the destination, so an
		// explicit request to stand on one is honored; it is never crossed on
		// the way to somewhere else.
		if (!_is_traversable_unchecked(neighbor_index) && neighbor_index != p_goal_index) {
			continue;
		}

		// A closed cell cannot reopen. An open cell already reached at or below
		// the current cell's cost cannot be improved through it either, because
		// every step costs at least zero — a prune, not an approximation.
		Node *neighbor = _acquire_node_at(neighbor_x, neighbor_y);
		if (neighbor->closed || (neighbor->open && neighbor->cost_from_start <= p_current_cost)) {
			continue;
		}

		if (p_has_blocked && blocked_lookup.has(neighbor_index)) {
			continue;
		}

		if (_is_crossing_blocked(p_current_index, neighbor_index, NEIGHBOR_SIDES[i], NEIGHBOR_OPPOSITE_SIDES[i])) {
			continue;
		}

		const double tentative = p_current_cost + cost_table[neighbor_code];
		if (!neighbor->open || tentative < neighbor->cost_from_start) {
			neighbor->cost_from_start = tentative;
			neighbor->parent = p_current_index;
			neighbor->open = true;
			const double heuristic = double(Math::abs(neighbor_x - p_goal_local.x) + Math::abs(neighbor_y - p_goal_local.y)) * step_floor;
			_heap_push({ neighbor_index, tentative + heuristic });
		}
	}
}

PackedVector2Array GridPathfinder2D::_search(const Vector2i &p_from, const Vector2i &p_to, const PackedVector2Array *p_blocked_cells) {
	PackedVector2Array path;

	ERR_FAIL_COND_V_MSG(searching, path, "A search is already running on this pathfinder; nested searches are not supported.");

	total_searches++;
	last_nodes_expanded = 0;

	// A request to go nowhere succeeds with an empty path, and is answered
	// before the endpoints are examined at all.
	if (p_from == p_to) {
		last_search_outcome = OUTCOME_FOUND;
		return path;
	}

	// Out-of-region endpoints are solid by definition, so this covers bounds.
	if (is_point_solid(p_from) || is_point_solid(p_to)) {
		last_search_outcome = OUTCOME_UNREACHABLE;
		return path;
	}

	const int32_t goal_index = _to_flat_index(p_to);
	bool has_blocked = false;
	if (p_blocked_cells != nullptr && !p_blocked_cells->is_empty()) {
		const Vector2 *cells = p_blocked_cells->ptr();
		for (int i = 0; i < p_blocked_cells->size(); i++) {
			const Vector2i cell = Vector2i(Math::round(cells[i].x), Math::round(cells[i].y));
			if (!is_in_bounds(cell)) {
				continue; // Can never turn up as a neighbor.
			}
			blocked_lookup.insert(_to_flat_index(cell));
		}
		has_blocked = !blocked_lookup.is_empty();
		if (has_blocked && blocked_lookup.has(goal_index)) {
			blocked_lookup.clear();
			last_search_outcome = OUTCOME_UNREACHABLE;
			return path;
		}
	}

	searching = true;

	const int32_t start_index = _to_flat_index(p_from);
	const Vector2i goal_local = p_to - region.position;
	const Vector2i start_local = p_from - region.position;
	const double step_floor = _min_step_cost();

	Node *start = _acquire_node(start_index);
	start->cost_from_start = 0.0;
	start->parent = -1;
	start->open = true;
	_heap_push({ start_index, double(Math::abs(start_local.x - goal_local.x) + Math::abs(start_local.y - goal_local.y)) * step_floor });

	SearchOutcome outcome = OUTCOME_UNREACHABLE;
	int64_t expanded = 0;

	while (!open_heap.is_empty()) {
		// Checked before popping, so a budget of N permits exactly N
		// expansions and a goal reached on the Nth still counts as found.
		if (node_budget > 0 && expanded >= node_budget) {
			outcome = OUTCOME_BUDGET_EXCEEDED;
			break;
		}

		const HeapEntry current = _heap_pop();
		Node *current_node = _acquire_node(current.flat_index);
		if (current_node->closed) {
			continue; // A stale entry left behind by an improved cell.
		}
		current_node->open = false;
		current_node->closed = true;
		expanded++;

		if (current.flat_index == goal_index) {
			// Walk the parent chain back from the goal, then lay it down in
			// travel order. The start cell is left out, the goal kept.
			LocalVector<int32_t> chain;
			chain.reserve(16);
			for (int32_t index = goal_index; index != start_index; index = _acquire_node(index)->parent) {
				chain.push_back(index);
			}
			path.resize(chain.size());
			Vector2 *points = path.ptrw();
			for (uint32_t i = 0; i < chain.size(); i++) {
				points[chain.size() - 1 - i] = _from_flat_index(chain[i]);
			}
			outcome = OUTCOME_FOUND;
			break;
		}

		_expand_neighbors(current.flat_index, goal_index, goal_local, current_node->cost_from_start, has_blocked);
	}

	searching = false;
	_release_scratch();

	// A partial path is never returned: on any outcome but FOUND the path is
	// empty, and the outcome is the only thing that tells an empty "arrived"
	// apart from an empty "gave up".
	if (outcome != OUTCOME_FOUND) {
		path.clear();
	}

	last_search_outcome = outcome;
	last_nodes_expanded = expanded;
	total_nodes_expanded += expanded;
	if (outcome == OUTCOME_BUDGET_EXCEEDED) {
		total_budget_exceeded++;
	}
	return path;
}

PackedVector2Array GridPathfinder2D::get_point_path(const Vector2i &p_from, const Vector2i &p_to) {
	return _search(p_from, p_to, nullptr);
}

PackedVector2Array GridPathfinder2D::get_point_path_avoiding(const Vector2i &p_from, const Vector2i &p_to, const PackedVector2Array &p_blocked_cells) {
	return _search(p_from, p_to, &p_blocked_cells);
}

GridPathfinder2D::SearchOutcome GridPathfinder2D::get_last_search_outcome() const {
	return last_search_outcome;
}

int64_t GridPathfinder2D::get_last_nodes_expanded() const {
	return last_nodes_expanded;
}

int64_t GridPathfinder2D::get_total_searches() const {
	return total_searches;
}

int64_t GridPathfinder2D::get_total_nodes_expanded() const {
	return total_nodes_expanded;
}

int64_t GridPathfinder2D::get_total_budget_exceeded() const {
	return total_budget_exceeded;
}

void GridPathfinder2D::reset_statistics() {
	last_nodes_expanded = 0;
	total_searches = 0;
	total_nodes_expanded = 0;
	total_budget_exceeded = 0;
}

// Reachability.

// Labels every non-solid cell with its connected component over the same
// crossing relation the search applies, and reports whether every component fit
// inside `p_max_label`. On false the labels written so far are abandoned by the
// caller, which retries in a wider element.
template <typename Label>
bool GridPathfinder2D::_flood_components(LocalVector<Label> &r_labels, int32_t p_max_label) const {
	const int32_t width = region.size.x;
	const int32_t cells = int32_t(r_labels.size());

	component_frontier.clear();

	// Claims a whole horizontal run the moment it is discovered, which keeps the
	// frontier proportional to pending runs rather than to cells: an open floor
	// is a handful of runs where it would otherwise be thousands of entries.
	auto claim = [&](int32_t p_seed, Label p_label) {
		const int32_t row_start = p_seed - p_seed % width;
		const int32_t row_end = row_start + width;
		int32_t left = p_seed;
		int32_t right = p_seed;
		while (left > row_start && !solid_table[cost_codes[left - 1]] &&
				!_is_crossing_blocked(left, left - 1, SIDE_LEFT, SIDE_RIGHT)) {
			left--;
		}
		while (right + 1 < row_end && !solid_table[cost_codes[right + 1]] &&
				!_is_crossing_blocked(right, right + 1, SIDE_RIGHT, SIDE_LEFT)) {
			right++;
		}
		for (int32_t i = left; i <= right; i++) {
			r_labels[i] = p_label;
		}
		component_frontier.push_back({ left, right });
	};

	int32_t next_label = NO_COMPONENT;
	for (int32_t start = 0; start < cells; start++) {
		if (r_labels[start] != 0 || solid_table[cost_codes[start]]) {
			continue;
		}
		if (next_label == p_max_label) {
			return false; // Give up rather than wrap.
		}
		next_label++;
		claim(start, Label(next_label));

		while (!component_frontier.is_empty()) {
			const ComponentRun run = component_frontier[component_frontier.size() - 1];
			component_frontier.resize(component_frontier.size() - 1);
			for (int32_t i = run.left; i <= run.right; i++) {
				const int32_t above = i - width;
				if (above >= 0 && r_labels[above] == 0 && !solid_table[cost_codes[above]] &&
						!_is_crossing_blocked(i, above, SIDE_TOP, SIDE_BOTTOM)) {
					claim(above, Label(next_label));
				}
				const int32_t below = i + width;
				if (below < cells && r_labels[below] == 0 && !solid_table[cost_codes[below]] &&
						!_is_crossing_blocked(i, below, SIDE_BOTTOM, SIDE_TOP)) {
					claim(below, Label(next_label));
				}
			}
		}
	}
	return true;
}

// Rebuilds the labeling when it is stale. A stale labeling is never served:
// the rebuild happens on the first query after an edit that could have changed
// it, at most once per such edit.
void GridPathfinder2D::_ensure_components() const {
	if (!components_stale) {
		return;
	}

	const int64_t cells = int64_t(region.size.x) * int64_t(region.size.y);
	if (cells == 0) {
		narrow_components.reset();
		wide_components.reset();
		components_stale = false;
		return;
	}

	// Keep whichever storage is already allocated across rebuilds.
	narrow_components.resize_initialized(cells);
	for (uint32_t i = 0; i < narrow_components.size(); i++) {
		narrow_components[i] = 0;
	}
	if (_flood_components(narrow_components, MAX_NARROW_COMPONENT_LABEL)) {
		wide_components.reset();
		components_stale = false;
		return;
	}

	// More components than 16 bits can name: redo it in 32.
	narrow_components.reset();
	wide_components.resize_initialized(cells);
	for (uint32_t i = 0; i < wide_components.size(); i++) {
		wide_components[i] = 0;
	}
	_flood_components(wide_components, MAX_COMPONENT_LABEL);
	components_stale = false;

	// The frontier is scratch, not state; its capacity is kept for next time.
	component_frontier.clear();
}

int32_t GridPathfinder2D::get_point_component(const Vector2i &p_point) const {
	if (!is_in_bounds(p_point)) {
		return NO_COMPONENT;
	}
	_ensure_components();
	return _component_at(_to_flat_index(p_point));
}

bool GridPathfinder2D::is_reachable(const Vector2i &p_from, const Vector2i &p_to) const {
	const int32_t from = get_point_component(p_from);
	if (from == NO_COMPONENT) {
		// A cell in no component is reachable from nothing, itself included:
		// there is no walk that starts there at all.
		return false;
	}
	return from == get_point_component(p_to);
}

void GridPathfinder2D::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_region", "region"), &GridPathfinder2D::set_region);
	ClassDB::bind_method(D_METHOD("get_region"), &GridPathfinder2D::get_region);
	ClassDB::bind_method(D_METHOD("get_size"), &GridPathfinder2D::get_size);
	ClassDB::bind_method(D_METHOD("is_in_bounds", "point"), &GridPathfinder2D::is_in_bounds);
	ClassDB::bind_method(D_METHOD("clear"), &GridPathfinder2D::clear);

	ClassDB::bind_method(D_METHOD("set_cost_denominator", "denominator"), &GridPathfinder2D::set_cost_denominator);
	ClassDB::bind_method(D_METHOD("get_cost_denominator"), &GridPathfinder2D::get_cost_denominator);
	ClassDB::bind_method(D_METHOD("set_solid_codes", "codes"), &GridPathfinder2D::set_solid_codes);
	ClassDB::bind_method(D_METHOD("get_solid_codes"), &GridPathfinder2D::get_solid_codes);
	ClassDB::bind_method(D_METHOD("set_cost_codes", "codes"), &GridPathfinder2D::set_cost_codes);
	ClassDB::bind_method(D_METHOD("get_cost_codes"), &GridPathfinder2D::get_cost_codes);
	ClassDB::bind_method(D_METHOD("update_cost_codes", "window", "codes"), &GridPathfinder2D::update_cost_codes);
	ClassDB::bind_method(D_METHOD("set_point_cost_code", "point", "code"), &GridPathfinder2D::set_point_cost_code);
	ClassDB::bind_method(D_METHOD("get_point_cost_code", "point"), &GridPathfinder2D::get_point_cost_code);
	ClassDB::bind_method(D_METHOD("get_point_cost", "point"), &GridPathfinder2D::get_point_cost);
	ClassDB::bind_method(D_METHOD("is_point_solid", "point"), &GridPathfinder2D::is_point_solid);

	ClassDB::bind_method(D_METHOD("set_blocked_side_bits", "bits"), &GridPathfinder2D::set_blocked_side_bits);
	ClassDB::bind_method(D_METHOD("get_blocked_side_bits"), &GridPathfinder2D::get_blocked_side_bits);
	ClassDB::bind_method(D_METHOD("set_blocked_sides", "masks"), &GridPathfinder2D::set_blocked_sides);
	ClassDB::bind_method(D_METHOD("get_blocked_sides"), &GridPathfinder2D::get_blocked_sides);
	ClassDB::bind_method(D_METHOD("update_blocked_sides", "window", "masks"), &GridPathfinder2D::update_blocked_sides);
	ClassDB::bind_method(D_METHOD("set_point_blocked_sides", "point", "sides"), &GridPathfinder2D::set_point_blocked_sides);
	ClassDB::bind_method(D_METHOD("get_point_blocked_sides", "point"), &GridPathfinder2D::get_point_blocked_sides);

	ClassDB::bind_method(D_METHOD("set_point_traversable", "point", "traversable"), &GridPathfinder2D::set_point_traversable);
	ClassDB::bind_method(D_METHOD("is_point_traversable", "point"), &GridPathfinder2D::is_point_traversable);
	ClassDB::bind_method(D_METHOD("update_traversable", "window", "flags"), &GridPathfinder2D::update_traversable);

	ClassDB::bind_method(D_METHOD("set_node_budget", "budget"), &GridPathfinder2D::set_node_budget);
	ClassDB::bind_method(D_METHOD("get_node_budget"), &GridPathfinder2D::get_node_budget);
	ClassDB::bind_method(D_METHOD("get_point_path", "from", "to"), &GridPathfinder2D::get_point_path);
	ClassDB::bind_method(D_METHOD("get_point_path_avoiding", "from", "to", "blocked_cells"), &GridPathfinder2D::get_point_path_avoiding);

	ClassDB::bind_method(D_METHOD("get_point_component", "point"), &GridPathfinder2D::get_point_component);
	ClassDB::bind_method(D_METHOD("is_reachable", "from", "to"), &GridPathfinder2D::is_reachable);

	ClassDB::bind_method(D_METHOD("get_last_search_outcome"), &GridPathfinder2D::get_last_search_outcome);
	ClassDB::bind_method(D_METHOD("get_last_nodes_expanded"), &GridPathfinder2D::get_last_nodes_expanded);
	ClassDB::bind_method(D_METHOD("get_total_searches"), &GridPathfinder2D::get_total_searches);
	ClassDB::bind_method(D_METHOD("get_total_nodes_expanded"), &GridPathfinder2D::get_total_nodes_expanded);
	ClassDB::bind_method(D_METHOD("get_total_budget_exceeded"), &GridPathfinder2D::get_total_budget_exceeded);
	ClassDB::bind_method(D_METHOD("reset_statistics"), &GridPathfinder2D::reset_statistics);

	ADD_PROPERTY(PropertyInfo(Variant::RECT2I, "region"), "set_region", "get_region");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "cost_denominator", PROPERTY_HINT_RANGE, "1,255,1,or_greater"), "set_cost_denominator", "get_cost_denominator");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_BYTE_ARRAY, "solid_codes"), "set_solid_codes", "get_solid_codes");
	ADD_PROPERTY(PropertyInfo(Variant::PACKED_BYTE_ARRAY, "blocked_side_bits"), "set_blocked_side_bits", "get_blocked_side_bits");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "node_budget", PROPERTY_HINT_RANGE, "0,65536,1,or_greater"), "set_node_budget", "get_node_budget");

	BIND_ENUM_CONSTANT(OUTCOME_NOT_RUN);
	BIND_ENUM_CONSTANT(OUTCOME_FOUND);
	BIND_ENUM_CONSTANT(OUTCOME_UNREACHABLE);
	BIND_ENUM_CONSTANT(OUTCOME_BUDGET_EXCEEDED);

	BIND_BITFIELD_FLAG(BARRIER_NONE);
	BIND_BITFIELD_FLAG(BARRIER_LEFT);
	BIND_BITFIELD_FLAG(BARRIER_TOP);
	BIND_BITFIELD_FLAG(BARRIER_RIGHT);
	BIND_BITFIELD_FLAG(BARRIER_BOTTOM);
}
