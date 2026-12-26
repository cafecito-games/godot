/**************************************************************************/
/*  test_grid_pathfinder_2d.h                                             */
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

#include "../grid_pathfinder_2d.h"
#include "astar_parity_fixture.gen.h"

#include "core/io/json.h"
#include "core/os/memory.h"
#include "core/os/os.h"
#include "tests/test_macros.h"

namespace TestGridPathfinder2D {

// `data/astar_parity.json` is a vendored copy, byte for byte, of a fixture
// generated from the implementation this search has to agree with. It is not
// edited here: regenerate it at the source and copy it over, and expect the
// cases below to fail until both sides have moved together. The file's own
// `comment` field names the generator and the command that rewrites it.
//
// The gate lives here rather than only downstream so that a change to the
// search fails the engine pull request that caused it, instead of surfacing
// later in whatever consumes the engine.

// The fixture speaks the cost scale the codes are authored on: one code per
// tenth of a unit, so a cost of 0.5 is code 5.
constexpr int FIXTURE_COST_DENOMINATOR = 10;

// The code standing for ordinary, unauthored terrain on that scale.
constexpr int FIXTURE_DEFAULT_COST_CODE = 10;

// The fixture's own barrier encoding, which is not the canonical `1 << Side`
// one: it names top=2, right=4, bottom=8, left=16. Feeding it straight to
// `blocked_side_bits` is what lets the cases be ingested with no translation
// pass, and exercises that remapping at the same time.
constexpr uint8_t FIXTURE_SIDE_BITS[4] = { 16, 2, 4, 8 };

// Every case runs on this budget unless it pins its own.
constexpr int FIXTURE_NODE_BUDGET = 16384;

static Vector2i point_from_array(const Array &p_pair) {
	return Vector2i(int(p_pair[0]), int(p_pair[1]));
}

// Translates one fixture case into the class's own surface. Solidity arrives as
// a character grid and cost as a float grid, so both fold into the one byte of
// cost code: a solid cell takes code 0, which the default `solid_codes` names
// as impassable.
static Ref<GridPathfinder2D> build_from_fixture_case(const Dictionary &p_case) {
	const int width = p_case["width"];
	const int height = p_case["height"];
	const Array walkable_rows = p_case["walkable"];

	Ref<GridPathfinder2D> pathfinder;
	pathfinder.instantiate();
	pathfinder->set_cost_denominator(FIXTURE_COST_DENOMINATOR);
	pathfinder->set_region(Rect2i(0, 0, width, height));

	PackedByteArray side_bits;
	side_bits.resize(4);
	for (int side = 0; side < 4; side++) {
		side_bits.write[side] = FIXTURE_SIDE_BITS[side];
	}
	pathfinder->set_blocked_side_bits(side_bits);

	const Array cost_rows = p_case.get("move_cost", Array());
	const Array barrier_rows = p_case.get("blocked_edges", Array());

	// `resize` leaves the new bytes uninitialized, and a case without
	// `blocked_edges` writes none of the masks.
	PackedByteArray cost_codes;
	cost_codes.resize(int64_t(width) * int64_t(height));
	cost_codes.fill(0);
	PackedByteArray barrier_masks;
	barrier_masks.resize(int64_t(width) * int64_t(height));
	barrier_masks.fill(0);

	for (int y = 0; y < height; y++) {
		const String walkable_row = walkable_rows[y];
		const Array cost_row = y < cost_rows.size() ? Array(cost_rows[y]) : Array();
		const Array barrier_row = y < barrier_rows.size() ? Array(barrier_rows[y]) : Array();
		for (int x = 0; x < width; x++) {
			const int64_t index = int64_t(y) * int64_t(width) + int64_t(x);

			int code = FIXTURE_DEFAULT_COST_CODE;
			if (x < cost_row.size()) {
				const double scaled = double(cost_row[x]) * FIXTURE_COST_DENOMINATOR;
				// A cost that is not a whole number of codes could not have been
				// authored, so it fails the case instead of being rounded away.
				REQUIRE_MESSAGE(scaled == Math::round(scaled), "Fixture cost is not a whole number of codes.");
				REQUIRE(scaled >= 0.0);
				REQUIRE(scaled < 256.0);
				code = int(scaled);
			}
			cost_codes.write[index] = walkable_row[x] == '.' ? uint8_t(code) : uint8_t(0);

			if (x < barrier_row.size()) {
				barrier_masks.write[index] = uint8_t(int(barrier_row[x]));
			}
		}
	}

	pathfinder->set_cost_codes(cost_codes);
	pathfinder->set_blocked_sides(barrier_masks);

	const Array route_obstacles = p_case.get("route_obstacles", Array());
	for (int i = 0; i < route_obstacles.size(); i++) {
		pathfinder->set_point_traversable(point_from_array(route_obstacles[i]), false);
	}

	pathfinder->set_node_budget(int(p_case.get("max_nodes", FIXTURE_NODE_BUDGET)));
	return pathfinder;
}

TEST_CASE("[GridPathfinder2D] Replays the search-parity fixture") {
	const Variant parsed = JSON::parse_string(String::utf8(ASTAR_PARITY_FIXTURE_JSON));
	REQUIRE(parsed.get_type() == Variant::DICTIONARY);
	const Dictionary fixture = parsed;
	const Array cases = fixture["cases"];
	REQUIRE(cases.size() == 19);

	for (int i = 0; i < cases.size(); i++) {
		const Dictionary test_case = cases[i];
		const String name = test_case["name"];

		Ref<GridPathfinder2D> pathfinder = build_from_fixture_case(test_case);
		const Vector2i from = point_from_array(test_case["start"]);
		const Vector2i to = point_from_array(test_case["goal"]);

		PackedVector2Array path;
		const Array blocked = test_case.get("blocked", Array());
		if (blocked.is_empty()) {
			path = pathfinder->get_point_path(from, to);
		} else {
			PackedVector2Array blocked_cells;
			for (int b = 0; b < blocked.size(); b++) {
				blocked_cells.push_back(point_from_array(blocked[b]));
			}
			path = pathfinder->get_point_path_avoiding(from, to, blocked_cells);
		}

		const bool expect_found = test_case["expect_found"];
		CHECK_MESSAGE((pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND) == expect_found,
				vformat("Case '%s' reported the wrong outcome.", name));

		// Element for element, not merely the same length and endpoints: two of
		// these cases exist only to catch a route that is equally short and
		// differently chosen.
		const Array expect_path = test_case["expect_path"];
		REQUIRE_MESSAGE(path.size() == expect_path.size(), vformat("Case '%s' returned a path of the wrong length.", name));
		for (int step = 0; step < expect_path.size(); step++) {
			const Vector2i expected = point_from_array(expect_path[step]);
			CHECK_MESSAGE(Vector2i(path[step]) == expected,
					vformat("Case '%s' diverges at step %d: expected %s, got %s.", name, step, expected, Vector2i(path[step])));
		}
	}
}

// Builds an open region whose cells all cost one unit.
static Ref<GridPathfinder2D> make_open_region(const Rect2i &p_region) {
	Ref<GridPathfinder2D> pathfinder;
	pathfinder.instantiate();
	pathfinder->set_region(p_region);
	PackedByteArray codes;
	codes.resize(int64_t(p_region.size.x) * int64_t(p_region.size.y));
	codes.fill(FIXTURE_DEFAULT_COST_CODE);
	pathfinder->set_cost_codes(codes);
	return pathfinder;
}

TEST_CASE("[GridPathfinder2D] A fresh region is impassable until costs are ingested") {
	Ref<GridPathfinder2D> pathfinder;
	pathfinder.instantiate();
	pathfinder->set_region(Rect2i(0, 0, 4, 4));

	// Code 0 is the default and the default `solid_codes` names it impassable,
	// so terrain nobody has described yet cannot be walked into.
	CHECK(pathfinder->get_point_cost_code(Vector2i(1, 1)) == 0);
	CHECK(pathfinder->is_point_solid(Vector2i(1, 1)));
	CHECK(pathfinder->get_point_path(Vector2i(0, 0), Vector2i(3, 3)).is_empty());
	CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_UNREACHABLE);
}

TEST_CASE("[GridPathfinder2D] Reassigning the region clears every layer") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 4, 4));
	pathfinder->set_point_blocked_sides(Vector2i(1, 1), GridPathfinder2D::BARRIER_TOP);
	pathfinder->set_point_traversable(Vector2i(2, 2), false);
	REQUIRE(pathfinder->get_point_blocked_sides(Vector2i(1, 1)) == GridPathfinder2D::BARRIER_TOP);
	REQUIRE_FALSE(pathfinder->is_point_traversable(Vector2i(2, 2)));

	pathfinder->set_region(Rect2i(0, 0, 5, 5));
	CHECK(pathfinder->get_size() == Vector2i(5, 5));
	CHECK(pathfinder->get_point_cost_code(Vector2i(1, 1)) == 0);
	CHECK(pathfinder->get_point_blocked_sides(Vector2i(1, 1)) == GridPathfinder2D::BARRIER_NONE);
	CHECK(pathfinder->is_point_traversable(Vector2i(2, 2)));

	// Including when the rectangle does not actually change.
	pathfinder->set_point_cost_code(Vector2i(1, 1), 42);
	pathfinder->set_region(Rect2i(0, 0, 5, 5));
	CHECK(pathfinder->get_point_cost_code(Vector2i(1, 1)) == 0);

	// `clear` empties the region outright, as it does on AStarGrid2D.
	pathfinder->clear();
	CHECK(pathfinder->get_region() == Rect2i());
	CHECK(pathfinder->get_size() == Vector2i());
}

TEST_CASE("[GridPathfinder2D] An unaddressable or negative region is rejected") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 4, 4));

	ERR_PRINT_OFF;
	pathfinder->set_region(Rect2i(0, 0, -1, 4));
	CHECK(pathfinder->get_region() == Rect2i(0, 0, 4, 4));
	// More cells than a 32-bit flat index can address.
	pathfinder->set_region(Rect2i(0, 0, 70000, 70000));
	CHECK(pathfinder->get_region() == Rect2i(0, 0, 4, 4));
	ERR_PRINT_ON;
}

TEST_CASE("[GridPathfinder2D] The region may be offset from the origin") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(-3, 7, 4, 3));
	CHECK(pathfinder->is_in_bounds(Vector2i(-3, 7)));
	CHECK(pathfinder->is_in_bounds(Vector2i(0, 9)));
	CHECK_FALSE(pathfinder->is_in_bounds(Vector2i(-4, 7)));
	CHECK_FALSE(pathfinder->is_in_bounds(Vector2i(1, 9)));

	const PackedVector2Array path = pathfinder->get_point_path(Vector2i(-3, 7), Vector2i(0, 7));
	REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
	REQUIRE(path.size() == 3);
	CHECK(Vector2i(path[0]) == Vector2i(-2, 7));
	CHECK(Vector2i(path[2]) == Vector2i(0, 7));
}

TEST_CASE("[GridPathfinder2D] A wrong-length cost array is rejected and changes nothing") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 4, 4));
	pathfinder->set_point_cost_code(Vector2i(0, 0), 5);

	PackedByteArray too_short;
	too_short.resize(15);
	too_short.fill(99);

	ERR_PRINT_OFF;
	pathfinder->set_cost_codes(too_short);
	ERR_PRINT_ON;

	CHECK(pathfinder->get_point_cost_code(Vector2i(0, 0)) == 5);
	for (int y = 0; y < 4; y++) {
		for (int x = 0; x < 4; x++) {
			const int expected = (x == 0 && y == 0) ? 5 : FIXTURE_DEFAULT_COST_CODE;
			CHECK(pathfinder->get_point_cost_code(Vector2i(x, y)) == expected);
		}
	}
}

TEST_CASE("[GridPathfinder2D] A window outside the region is rejected") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 4, 4));
	PackedByteArray codes;
	codes.resize(4);
	codes.fill(20);

	ERR_PRINT_OFF;
	pathfinder->update_cost_codes(Rect2i(3, 3, 2, 2), codes); // Hangs off the edge.
	pathfinder->update_cost_codes(Rect2i(0, 0, 3, 3), codes); // Right place, wrong length.
	ERR_PRINT_ON;

	CHECK(pathfinder->get_point_cost_code(Vector2i(3, 3)) == FIXTURE_DEFAULT_COST_CODE);
	CHECK(pathfinder->get_point_cost_code(Vector2i(0, 0)) == FIXTURE_DEFAULT_COST_CODE);
}

TEST_CASE("[GridPathfinder2D] A windowed ingest touches only its window") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 6, 6));

	PackedByteArray window_codes;
	window_codes.resize(4);
	window_codes.write[0] = 5;
	window_codes.write[1] = 6;
	window_codes.write[2] = 7;
	window_codes.write[3] = 8;
	pathfinder->update_cost_codes(Rect2i(2, 3, 2, 2), window_codes);

	CHECK(pathfinder->get_point_cost_code(Vector2i(2, 3)) == 5);
	CHECK(pathfinder->get_point_cost_code(Vector2i(3, 3)) == 6);
	CHECK(pathfinder->get_point_cost_code(Vector2i(2, 4)) == 7);
	CHECK(pathfinder->get_point_cost_code(Vector2i(3, 4)) == 8);

	for (int y = 0; y < 6; y++) {
		for (int x = 0; x < 6; x++) {
			if (x >= 2 && x <= 3 && y >= 3 && y <= 4) {
				continue;
			}
			CHECK(pathfinder->get_point_cost_code(Vector2i(x, y)) == FIXTURE_DEFAULT_COST_CODE);
		}
	}
}

// The cheapest cell in the region sets the heuristic's lower bound. A windowed
// ingest must keep that bound exact in both directions, including the hard one
// where the window takes the cheapest cell away. Rather than reach inside for
// the bound, this compares a windowed build against a whole-region one that is
// free to rescan: an ingest that let the bound go stale would expand a
// different number of nodes, or return a different route.
TEST_CASE("[GridPathfinder2D] A windowed ingest matches a whole-region one exactly") {
	const Rect2i area(0, 0, 24, 24);

	PackedByteArray initial;
	initial.resize(24 * 24);
	initial.fill(20);
	initial.write[13 * 24 + 4] = 3; // The one cheap cell, inside the window below.

	PackedByteArray final_codes = initial.duplicate();
	PackedByteArray window_codes;
	window_codes.resize(16);
	for (int y = 0; y < 4; y++) {
		for (int x = 0; x < 4; x++) {
			const uint8_t code = uint8_t(30 + y * 4 + x);
			window_codes.write[y * 4 + x] = code;
			final_codes.write[(12 + y) * 24 + (3 + x)] = code;
		}
	}

	Ref<GridPathfinder2D> whole;
	whole.instantiate();
	whole->set_region(area);
	whole->set_cost_codes(final_codes);

	Ref<GridPathfinder2D> windowed;
	windowed.instantiate();
	windowed->set_region(area);
	windowed->set_cost_codes(initial);
	windowed->update_cost_codes(Rect2i(3, 12, 4, 4), window_codes);

	REQUIRE(whole->get_cost_codes() == windowed->get_cost_codes());

	const Vector2i queries[4][2] = {
		{ Vector2i(0, 0), Vector2i(23, 23) },
		{ Vector2i(0, 23), Vector2i(23, 0) },
		{ Vector2i(5, 14), Vector2i(20, 2) },
		{ Vector2i(12, 12), Vector2i(1, 1) },
	};
	for (int i = 0; i < 4; i++) {
		const PackedVector2Array expected = whole->get_point_path(queries[i][0], queries[i][1]);
		const PackedVector2Array actual = windowed->get_point_path(queries[i][0], queries[i][1]);
		CHECK(whole->get_last_search_outcome() == windowed->get_last_search_outcome());
		CHECK_MESSAGE(expected == actual, vformat("Query %d took a different route after a windowed ingest.", i));
		CHECK_MESSAGE(whole->get_last_nodes_expanded() == windowed->get_last_nodes_expanded(),
				vformat("Query %d expanded a different number of nodes after a windowed ingest.", i));
	}
}

TEST_CASE("[GridPathfinder2D] Side bits are remapped on ingest and reported canonically") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 2, 2));

	PackedByteArray side_bits;
	side_bits.resize(4);
	side_bits.write[0] = 16; // Left.
	side_bits.write[1] = 2; // Top.
	side_bits.write[2] = 4; // Right.
	side_bits.write[3] = 8; // Bottom.
	pathfinder->set_blocked_side_bits(side_bits);
	CHECK(pathfinder->get_blocked_side_bits() == side_bits);

	PackedByteArray masks;
	masks.resize(4);
	masks.write[0] = 16; // Left, in the caller's encoding.
	masks.write[1] = 2 | 4; // Top and right.
	masks.write[2] = 0;
	masks.write[3] = 8 | 16; // Bottom and left.
	pathfinder->set_blocked_sides(masks);

	// Reported in the canonical `1 << Side` encoding whatever went in.
	CHECK(pathfinder->get_point_blocked_sides(Vector2i(0, 0)) == GridPathfinder2D::BARRIER_LEFT);
	CHECK(pathfinder->get_point_blocked_sides(Vector2i(1, 0)) == (GridPathfinder2D::BARRIER_TOP | GridPathfinder2D::BARRIER_RIGHT));
	CHECK(pathfinder->get_point_blocked_sides(Vector2i(0, 1)) == GridPathfinder2D::BARRIER_NONE);
	CHECK(pathfinder->get_point_blocked_sides(Vector2i(1, 1)) == (GridPathfinder2D::BARRIER_BOTTOM | GridPathfinder2D::BARRIER_LEFT));

	// Single-cell writes are always in canonical bits, never the caller's.
	pathfinder->set_point_blocked_sides(Vector2i(0, 1), GridPathfinder2D::BARRIER_RIGHT);
	CHECK(pathfinder->get_point_blocked_sides(Vector2i(0, 1)) == GridPathfinder2D::BARRIER_RIGHT);
}

TEST_CASE("[GridPathfinder2D] Malformed side bits are rejected") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 2, 2));
	const PackedByteArray original = pathfinder->get_blocked_side_bits();

	PackedByteArray candidate;
	ERR_PRINT_OFF;
	candidate.resize(3); // Too few.
	candidate.fill(1);
	pathfinder->set_blocked_side_bits(candidate);
	CHECK(pathfinder->get_blocked_side_bits() == original);

	candidate.resize(4);
	candidate.write[0] = 1;
	candidate.write[1] = 2;
	candidate.write[2] = 0; // Zero.
	candidate.write[3] = 8;
	pathfinder->set_blocked_side_bits(candidate);
	CHECK(pathfinder->get_blocked_side_bits() == original);

	candidate.write[2] = 6; // Two bits at once.
	pathfinder->set_blocked_side_bits(candidate);
	CHECK(pathfinder->get_blocked_side_bits() == original);

	candidate.write[2] = 2; // Already taken by top.
	pathfinder->set_blocked_side_bits(candidate);
	CHECK(pathfinder->get_blocked_side_bits() == original);
	ERR_PRINT_ON;
}

TEST_CASE("[GridPathfinder2D] Either side of a shared edge blocks the crossing") {
	// Two cells side by side; the only way across is the edge between them.
	SUBCASE("From the near cell's own mask") {
		Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 2, 1));
		pathfinder->set_point_blocked_sides(Vector2i(0, 0), GridPathfinder2D::BARRIER_RIGHT);
		CHECK(pathfinder->get_point_path(Vector2i(0, 0), Vector2i(1, 0)).is_empty());
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_UNREACHABLE);
	}

	SUBCASE("From the far cell's own mask") {
		Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 2, 1));
		pathfinder->set_point_blocked_sides(Vector2i(1, 0), GridPathfinder2D::BARRIER_LEFT);
		CHECK(pathfinder->get_point_path(Vector2i(0, 0), Vector2i(1, 0)).is_empty());
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_UNREACHABLE);
	}

	SUBCASE("A barrier on an unrelated side blocks nothing") {
		Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 2, 1));
		pathfinder->set_point_blocked_sides(Vector2i(0, 0), GridPathfinder2D::BARRIER_TOP | GridPathfinder2D::BARRIER_BOTTOM | GridPathfinder2D::BARRIER_LEFT);
		CHECK(pathfinder->get_point_path(Vector2i(0, 0), Vector2i(1, 0)).size() == 1);
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
	}

	SUBCASE("Vertically, in both directions") {
		Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 1, 2));
		pathfinder->set_point_blocked_sides(Vector2i(0, 1), GridPathfinder2D::BARRIER_TOP);
		CHECK(pathfinder->get_point_path(Vector2i(0, 0), Vector2i(0, 1)).is_empty());
		CHECK(pathfinder->get_point_path(Vector2i(0, 1), Vector2i(0, 0)).is_empty());
	}
}

TEST_CASE("[GridPathfinder2D] A non-traversable cell may be an endpoint but not a step") {
	// A 3x1 corridor whose middle cell cannot be routed through.
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 3, 1));
	pathfinder->set_point_traversable(Vector2i(1, 0), false);
	CHECK_FALSE(pathfinder->is_point_traversable(Vector2i(1, 0)));

	// It is still ordinary terrain for cost purposes, just not a through route.
	CHECK_FALSE(pathfinder->is_point_solid(Vector2i(1, 0)));
	CHECK(pathfinder->get_point_cost(Vector2i(1, 0)) == 1.0);

	SUBCASE("Never crossed on the way somewhere else") {
		CHECK(pathfinder->get_point_path(Vector2i(0, 0), Vector2i(2, 0)).is_empty());
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_UNREACHABLE);
	}

	SUBCASE("Accepted as the destination") {
		const PackedVector2Array path = pathfinder->get_point_path(Vector2i(0, 0), Vector2i(1, 0));
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
		REQUIRE(path.size() == 1);
		CHECK(Vector2i(path[0]) == Vector2i(1, 0));
	}

	SUBCASE("Accepted as the origin") {
		const PackedVector2Array path = pathfinder->get_point_path(Vector2i(1, 0), Vector2i(2, 0));
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
		REQUIRE(path.size() == 1);
		CHECK(Vector2i(path[0]) == Vector2i(2, 0));
	}

	SUBCASE("Ingested in bulk, non-zero meaning traversable") {
		PackedByteArray flags;
		flags.resize(3);
		flags.write[0] = 1;
		flags.write[1] = 1;
		flags.write[2] = 0;
		pathfinder->update_traversable(Rect2i(0, 0, 3, 1), flags);
		CHECK(pathfinder->is_point_traversable(Vector2i(1, 0)));
		CHECK_FALSE(pathfinder->is_point_traversable(Vector2i(2, 0)));
	}
}

TEST_CASE("[GridPathfinder2D] The node budget bounds a search and says so") {
	// A wall across the region with its only gap at the far edge defeats a
	// Manhattan heuristic, so the search floods one side before finding its way.
	const int width = 40;
	const int height = 40;
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, width, height));
	for (int x = 0; x < width - 1; x++) {
		pathfinder->set_point_cost_code(Vector2i(x, 20), 0);
	}

	SUBCASE("A budget of zero is unlimited") {
		pathfinder->set_node_budget(0);
		const PackedVector2Array path = pathfinder->get_point_path(Vector2i(0, 0), Vector2i(0, height - 1));
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
		CHECK(path.size() > 0);
		CHECK(pathfinder->get_last_nodes_expanded() > 512);
	}

	SUBCASE("A budget it cannot afford reports exhaustion, not unreachability") {
		pathfinder->set_node_budget(512);
		const PackedVector2Array path = pathfinder->get_point_path(Vector2i(0, 0), Vector2i(0, height - 1));
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_BUDGET_EXCEEDED);
		CHECK(path.is_empty()); // Never a partial route.
		CHECK(pathfinder->get_last_nodes_expanded() == 512);
	}

	SUBCASE("A goal reached on the last node of the budget still counts as found") {
		pathfinder->set_node_budget(0);
		pathfinder->get_point_path(Vector2i(0, 0), Vector2i(0, 5));
		const int64_t needed = pathfinder->get_last_nodes_expanded();
		REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);

		pathfinder->set_node_budget(int(needed));
		pathfinder->get_point_path(Vector2i(0, 0), Vector2i(0, 5));
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);

		pathfinder->set_node_budget(int(needed) - 1);
		pathfinder->get_point_path(Vector2i(0, 0), Vector2i(0, 5));
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_BUDGET_EXCEEDED);
	}
}

TEST_CASE("[GridPathfinder2D] Unusable endpoints are unreachable rather than an error") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 4, 4));
	pathfinder->set_point_cost_code(Vector2i(2, 2), 0); // Solid.

	const Vector2i unusable[4][2] = {
		{ Vector2i(-1, 0), Vector2i(1, 1) }, // Origin out of the region.
		{ Vector2i(0, 0), Vector2i(9, 9) }, // Destination out of the region.
		{ Vector2i(2, 2), Vector2i(0, 0) }, // Origin solid.
		{ Vector2i(0, 0), Vector2i(2, 2) }, // Destination solid.
	};
	for (int i = 0; i < 4; i++) {
		CHECK(pathfinder->get_point_path(unusable[i][0], unusable[i][1]).is_empty());
		CHECK_MESSAGE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_UNREACHABLE,
				vformat("Endpoint pair %d should be unreachable.", i));
	}

	// Going nowhere succeeds, with nothing to walk.
	CHECK(pathfinder->get_point_path(Vector2i(1, 1), Vector2i(1, 1)).is_empty());
	CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
}

TEST_CASE("[GridPathfinder2D] Cells blocked for one search are avoided or fatal to it") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 6, 3));

	PackedVector2Array blocked;
	blocked.push_back(Vector2(2, 1));
	blocked.push_back(Vector2(3, 1));

	SUBCASE("A blocked cell is routed around") {
		const PackedVector2Array path = pathfinder->get_point_path_avoiding(Vector2i(0, 1), Vector2i(5, 1), blocked);
		REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
		for (int i = 0; i < path.size(); i++) {
			CHECK(Vector2i(path[i]) != Vector2i(2, 1));
			CHECK(Vector2i(path[i]) != Vector2i(3, 1));
		}
	}

	SUBCASE("A blocked destination is unreachable at once") {
		PackedVector2Array blocked_goal;
		blocked_goal.push_back(Vector2(5, 1));
		CHECK(pathfinder->get_point_path_avoiding(Vector2i(0, 1), Vector2i(5, 1), blocked_goal).is_empty());
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_UNREACHABLE);
		CHECK(pathfinder->get_last_nodes_expanded() == 0);
	}

	SUBCASE("The origin is never consulted against the set") {
		PackedVector2Array blocked_origin;
		blocked_origin.push_back(Vector2(0, 1));
		const PackedVector2Array path = pathfinder->get_point_path_avoiding(Vector2i(0, 1), Vector2i(2, 1), blocked_origin);
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
		CHECK(path.size() == 2);
	}

	SUBCASE("Cells outside the region are ignored") {
		PackedVector2Array outside;
		outside.push_back(Vector2(-5, -5));
		outside.push_back(Vector2(99, 99));
		CHECK(pathfinder->get_point_path_avoiding(Vector2i(0, 1), Vector2i(5, 1), outside).size() == 5);
		CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
	}

	SUBCASE("A blocked set affects only the search it is given to") {
		pathfinder->get_point_path_avoiding(Vector2i(0, 1), Vector2i(5, 1), blocked);
		const PackedVector2Array after = pathfinder->get_point_path(Vector2i(0, 1), Vector2i(5, 1));
		REQUIRE(after.size() == 5);
		CHECK(Vector2i(after[1]) == Vector2i(2, 1)); // Walked straight through.
	}
}

TEST_CASE("[GridPathfinder2D] Statistics count every search and its cost") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 8, 8));
	CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_NOT_RUN);
	CHECK(pathfinder->get_total_searches() == 0);

	pathfinder->get_point_path(Vector2i(0, 0), Vector2i(7, 7));
	REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
	const int64_t first_expanded = pathfinder->get_last_nodes_expanded();
	CHECK(first_expanded > 0);
	CHECK(pathfinder->get_total_searches() == 1);
	CHECK(pathfinder->get_total_nodes_expanded() == first_expanded);
	CHECK(pathfinder->get_total_budget_exceeded() == 0);

	// A rejection before the first expansion still counts as a search.
	pathfinder->get_point_path(Vector2i(0, 0), Vector2i(99, 99));
	CHECK(pathfinder->get_total_searches() == 2);
	CHECK(pathfinder->get_total_nodes_expanded() == first_expanded);

	pathfinder->set_node_budget(3);
	pathfinder->get_point_path(Vector2i(0, 0), Vector2i(7, 7));
	REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_BUDGET_EXCEEDED);
	CHECK(pathfinder->get_total_searches() == 3);
	CHECK(pathfinder->get_total_budget_exceeded() == 1);
	CHECK(pathfinder->get_total_nodes_expanded() == first_expanded + 3);

	pathfinder->reset_statistics();
	CHECK(pathfinder->get_total_searches() == 0);
	CHECK(pathfinder->get_total_nodes_expanded() == 0);
	CHECK(pathfinder->get_total_budget_exceeded() == 0);
	CHECK(pathfinder->get_last_nodes_expanded() == 0);
}

TEST_CASE("[GridPathfinder2D] Repeated searches reuse their scratch and do not drift") {
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, 48, 48));
	pathfinder->set_point_traversable(Vector2i(10, 10), false);
	pathfinder->set_point_cost_code(Vector2i(20, 20), 0);
	pathfinder->set_point_blocked_sides(Vector2i(30, 30), GridPathfinder2D::BARRIER_RIGHT);

	const PackedVector2Array reference = pathfinder->get_point_path(Vector2i(0, 0), Vector2i(47, 47));
	REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
	REQUIRE_FALSE(reference.is_empty());
	const int64_t reference_expanded = pathfinder->get_last_nodes_expanded();

	// Settle the scratch pool before measuring, so the first search's one-off
	// growth is not counted as drift.
	for (int i = 0; i < 16; i++) {
		pathfinder->get_point_path(Vector2i(0, 0), Vector2i(47, 47));
	}
	const uint64_t settled = Memory::get_mem_usage();

	for (int i = 0; i < 2000; i++) {
		const PackedVector2Array repeat = pathfinder->get_point_path(Vector2i(0, 0), Vector2i(47, 47));
		// Byte-identical, not merely equivalent: the same inputs must always
		// give the same route and the same amount of work.
		REQUIRE(repeat == reference);
		REQUIRE(pathfinder->get_last_nodes_expanded() == reference_expanded);
	}

#ifdef DEBUG_ENABLED
	// Allocation tracking is only compiled in on a debug build.
	if (settled > 0) {
		const int64_t drift = int64_t(Memory::get_mem_usage()) - int64_t(settled);
		MESSAGE("Allocation drift over 2000 searches: ", drift, " bytes");
		CHECK(drift <= 0);
	}
#endif
}

TEST_CASE("[GridPathfinder2D] A search allocates for its budget, not for its region") {
	// 4,000,000 cells. One node per cell would be 64 MiB of search state for a
	// budget that can touch at most 16,384 of them.
	const Rect2i area(0, 0, 2000, 2000);
	Ref<GridPathfinder2D> pathfinder;
	pathfinder.instantiate();
	pathfinder->set_region(area);
	PackedByteArray codes;
	codes.resize(int64_t(area.size.x) * int64_t(area.size.y));
	codes.fill(FIXTURE_DEFAULT_COST_CODE);
	pathfinder->set_cost_codes(codes);
	pathfinder->set_node_budget(16384);

	// Wall the destination off so the whole budget is genuinely spent.
	for (int y = 990; y <= 1010; y++) {
		pathfinder->set_point_cost_code(Vector2i(990, y), 0);
		pathfinder->set_point_cost_code(Vector2i(1010, y), 0);
	}
	for (int x = 990; x <= 1010; x++) {
		pathfinder->set_point_cost_code(Vector2i(x, 990), 0);
		pathfinder->set_point_cost_code(Vector2i(x, 1010), 0);
	}

	const uint64_t before = Memory::get_mem_usage();
	pathfinder->get_point_path(Vector2i(0, 0), Vector2i(1000, 1000));
	REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_BUDGET_EXCEEDED);
	REQUIRE(pathfinder->get_last_nodes_expanded() == 16384);
	const uint64_t after = Memory::get_mem_usage();

#ifdef DEBUG_ENABLED
	if (before > 0) {
		const int64_t grew = int64_t(after) - int64_t(before);
		MESSAGE("Scratch retained after a 16,384-node search on 2000x2000: ", grew, " bytes");
		// The retained block cap is 256 blocks of 4 KiB, so an honest
		// implementation stays near 1 MiB however large the region is.
		CHECK(grew < 4 * 1024 * 1024);
	}
#endif
}

// Reproduces the two measurements the class exists to improve, so the claim is
// checkable rather than remembered. The bounds are deliberately loose: they are
// here to catch a change that alters the algorithm's complexity, not to hold a
// shared build machine to a stopwatch. The real figures are printed.
TEST_CASE("[GridPathfinder2D] Benchmark: a 200x200 region on a 16,384-node budget") {
	const Rect2i area(0, 0, 200, 200);
	Ref<GridPathfinder2D> pathfinder;
	pathfinder.instantiate();
	pathfinder->set_region(area);
	PackedByteArray codes;
	codes.resize(200 * 200);
	codes.fill(FIXTURE_DEFAULT_COST_CODE);
	pathfinder->set_cost_codes(codes);
	pathfinder->set_node_budget(16384);

	// Warm the scratch pool so the figures describe a steady-state search.
	pathfinder->get_point_path(Vector2i(0, 0), Vector2i(99, 99));

	{
		const uint64_t started = OS::get_singleton()->get_ticks_usec();
		const PackedVector2Array path = pathfinder->get_point_path(Vector2i(0, 0), Vector2i(99, 99));
		const uint64_t elapsed = OS::get_singleton()->get_ticks_usec() - started;
		REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND);
		CHECK(path.size() == 198);
		MESSAGE("198-cell diagonal: ", elapsed, " us over ", pathfinder->get_last_nodes_expanded(), " expanded cells");
		CHECK(elapsed < 5000);
	}

	{
		// Seal a room around the destination; the budget then burns out.
		for (int y = 95; y <= 105; y++) {
			pathfinder->set_point_cost_code(Vector2i(95, y), 0);
			pathfinder->set_point_cost_code(Vector2i(105, y), 0);
		}
		for (int x = 95; x <= 105; x++) {
			pathfinder->set_point_cost_code(Vector2i(x, 95), 0);
			pathfinder->set_point_cost_code(Vector2i(x, 105), 0);
		}

		pathfinder->get_point_path(Vector2i(0, 0), Vector2i(100, 100));
		const uint64_t started = OS::get_singleton()->get_ticks_usec();
		const PackedVector2Array path = pathfinder->get_point_path(Vector2i(0, 0), Vector2i(100, 100));
		const uint64_t elapsed = OS::get_singleton()->get_ticks_usec() - started;
		REQUIRE(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_BUDGET_EXCEEDED);
		CHECK(path.is_empty());
		CHECK(pathfinder->get_last_nodes_expanded() == 16384);
		MESSAGE("Walled destination, budget spent: ", elapsed, " us over ", pathfinder->get_last_nodes_expanded(), " expanded cells");
		CHECK(elapsed < 60000);
	}
}

// A windowed ingest must do work proportional to its window, not to the region.
TEST_CASE("[GridPathfinder2D] A windowed ingest does no whole-region work") {
	const Rect2i area(0, 0, 2000, 2000);
	Ref<GridPathfinder2D> pathfinder;
	pathfinder.instantiate();
	pathfinder->set_region(area);
	PackedByteArray codes;
	codes.resize(int64_t(area.size.x) * int64_t(area.size.y));
	codes.fill(FIXTURE_DEFAULT_COST_CODE);

	const uint64_t whole_started = OS::get_singleton()->get_ticks_usec();
	pathfinder->set_cost_codes(codes);
	const uint64_t whole_elapsed = OS::get_singleton()->get_ticks_usec() - whole_started;

	PackedByteArray window_codes;
	window_codes.resize(16);
	window_codes.fill(7);

	const int windows = 1000;
	const uint64_t windowed_started = OS::get_singleton()->get_ticks_usec();
	for (int i = 0; i < windows; i++) {
		pathfinder->update_cost_codes(Rect2i((i * 4) % 1996, (i * 7) % 1996, 4, 4), window_codes);
	}
	const uint64_t windowed_elapsed = OS::get_singleton()->get_ticks_usec() - windowed_started;

	MESSAGE("One whole-region ingest of 4,000,000 cells: ", whole_elapsed, " us");
	MESSAGE(windows, " windowed ingests of 16 cells each: ", windowed_elapsed, " us");

	// A thousand small windows touch 16,000 cells against the region's four
	// million, so even one hidden rescan among them would dominate this.
	CHECK(windowed_elapsed < whole_elapsed);
}

TEST_CASE("[GridPathfinder2D] Reachability agrees with the search on every parity case") {
	// The components are built over solidity and barriers only, ignoring
	// per-search blocking, so they are a superset relation: a pair the
	// labeling calls disconnected can never be joined by a search, and a
	// search that found a route proves the pair was connected. Both directions
	// are checked against all 19 recorded cases.
	const Variant parsed = JSON::parse_string(String::utf8(ASTAR_PARITY_FIXTURE_JSON));
	REQUIRE(parsed.get_type() == Variant::DICTIONARY);
	const Dictionary fixture = parsed;
	const Array cases = fixture["cases"];
	REQUIRE(cases.size() == 19);

	for (int case_index = 0; case_index < cases.size(); case_index++) {
		const Dictionary test_case = cases[case_index];
		Ref<GridPathfinder2D> pathfinder = build_from_fixture_case(test_case);
		const Vector2i from = point_from_array(test_case["start"]);
		const Vector2i to = point_from_array(test_case["goal"]);

		const bool reachable = pathfinder->is_reachable(from, to);
		const PackedVector2Array route = pathfinder->get_point_path(from, to);
		const bool found = pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_FOUND;

		if (found && from != to) {
			CHECK_MESSAGE(reachable, vformat("case %d (%s): the search routed between a pair the labeling calls disconnected", case_index, String(test_case["name"])));
		}
		if (!reachable && from != to) {
			CHECK_MESSAGE(!found, vformat("case %d (%s): the labeling calls the pair disconnected yet the search found a route", case_index, String(test_case["name"])));
		}
	}
}

TEST_CASE("[GridPathfinder2D] Component labeling") {
	Ref<GridPathfinder2D> pathfinder;

	SUBCASE("An open region is one component") {
		pathfinder = make_open_region(Rect2i(0, 0, 8, 6));
		const int32_t label = pathfinder->get_point_component(Vector2i(0, 0));
		CHECK(label != 0);
		for (int y = 0; y < 6; y++) {
			for (int x = 0; x < 8; x++) {
				CHECK(pathfinder->get_point_component(Vector2i(x, y)) == label);
			}
		}
		CHECK(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(7, 5)));
	}

	SUBCASE("A solid cell belongs to no component and reaches nothing, itself included") {
		pathfinder = make_open_region(Rect2i(0, 0, 4, 1));
		pathfinder->set_point_cost_code(Vector2i(2, 0), 0);

		CHECK(pathfinder->get_point_component(Vector2i(2, 0)) == 0);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(2, 0), Vector2i(2, 0)));
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(2, 0)));
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(2, 0), Vector2i(0, 0)));
	}

	SUBCASE("A wall splits the region, and carving a door merges it") {
		pathfinder = make_open_region(Rect2i(0, 0, 7, 5));
		for (int y = 0; y < 5; y++) {
			pathfinder->set_point_cost_code(Vector2i(3, y), 0);
		}

		const int32_t west = pathfinder->get_point_component(Vector2i(0, 0));
		const int32_t east = pathfinder->get_point_component(Vector2i(6, 0));
		CHECK(west != 0);
		CHECK(east != 0);
		CHECK(west != east);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(6, 0)));
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(6, 0), Vector2i(0, 0)));

		// Carving a door must rebuild the labeling, not serve the stale one.
		pathfinder->set_point_cost_code(Vector2i(3, 2), 10);
		CHECK(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(6, 0)));
		CHECK(pathfinder->get_point_component(Vector2i(0, 0)) == pathfinder->get_point_component(Vector2i(6, 0)));

		// Sealing it again must split them back.
		pathfinder->set_point_cost_code(Vector2i(3, 2), 0);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(6, 0)));
	}

	SUBCASE("Barriers alone split a region with no solid cell in it") {
		pathfinder = make_open_region(Rect2i(0, 0, 6, 4));
		// A full-height fence down one column edge: every cell stays walkable.
		for (int y = 0; y < 4; y++) {
			pathfinder->set_point_blocked_sides(Vector2i(3, y), GridPathfinder2D::BARRIER_LEFT);
		}

		CHECK(pathfinder->get_point_component(Vector2i(2, 0)) != 0);
		CHECK(pathfinder->get_point_component(Vector2i(3, 0)) != 0);
		CHECK(pathfinder->get_point_component(Vector2i(2, 0)) != pathfinder->get_point_component(Vector2i(3, 0)));
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(5, 3)));

		// Lifting one segment of the fence reconnects both sides.
		pathfinder->set_point_blocked_sides(Vector2i(3, 1), GridPathfinder2D::BARRIER_NONE);
		CHECK(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(5, 3)));
	}

	SUBCASE("A barrier is honored from either side of the shared edge") {
		pathfinder = make_open_region(Rect2i(0, 0, 2, 1));
		CHECK(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(1, 0)));

		// Declared on the west cell's right side only.
		pathfinder->set_point_blocked_sides(Vector2i(0, 0), GridPathfinder2D::BARRIER_RIGHT);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(1, 0)));

		// And on the east cell's left side only.
		pathfinder->set_point_blocked_sides(Vector2i(0, 0), GridPathfinder2D::BARRIER_NONE);
		pathfinder->set_point_blocked_sides(Vector2i(1, 0), GridPathfinder2D::BARRIER_LEFT);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(1, 0)));
	}

	SUBCASE("Out of bounds and an empty region answer no component") {
		pathfinder = make_open_region(Rect2i(0, 0, 3, 3));
		CHECK(pathfinder->get_point_component(Vector2i(-1, 0)) == 0);
		CHECK(pathfinder->get_point_component(Vector2i(3, 3)) == 0);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(9, 9)));

		pathfinder->set_region(Rect2i(0, 0, 0, 0));
		CHECK(pathfinder->get_point_component(Vector2i(0, 0)) == 0);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(0, 0)));
	}

	SUBCASE("A region with an offset origin labels in region space") {
		pathfinder = make_open_region(Rect2i(-4, -3, 5, 4));
		pathfinder->set_point_cost_code(Vector2i(-2, -3), 0);
		pathfinder->set_point_cost_code(Vector2i(-2, -2), 0);
		pathfinder->set_point_cost_code(Vector2i(-2, -1), 0);
		pathfinder->set_point_cost_code(Vector2i(-2, 0), 0);

		CHECK(pathfinder->get_point_component(Vector2i(-4, -3)) != 0);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(-4, -3), Vector2i(0, 0)));
		CHECK(pathfinder->is_reachable(Vector2i(-4, -3), Vector2i(-3, 0)));
	}

	SUBCASE("Rebuilding after a region change does not serve labels from the old one") {
		pathfinder = make_open_region(Rect2i(0, 0, 4, 4));
		CHECK(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(3, 3)));

		// A fresh region is solid everywhere, so nothing is in a component.
		pathfinder->set_region(Rect2i(0, 0, 2, 2));
		CHECK(pathfinder->get_point_component(Vector2i(0, 0)) == 0);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(1, 1)));
	}

	SUBCASE("Redeclaring which codes are solid rebuilds the labeling") {
		pathfinder = make_open_region(Rect2i(0, 0, 5, 1));
		pathfinder->set_point_cost_code(Vector2i(2, 0), 7);
		CHECK(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(4, 0)));

		PackedByteArray solid;
		solid.push_back(0);
		solid.push_back(7);
		pathfinder->set_solid_codes(solid);
		CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(4, 0)));
		CHECK(pathfinder->get_point_component(Vector2i(2, 0)) == 0);
	}
}

TEST_CASE("[GridPathfinder2D] Component labeling widens past what 16 bits can name") {
	// A checkerboard of lone open cells: with four-directional movement every
	// one of them is its own component. At 512x512 that is 131072 of them,
	// twice what a uint16 label can carry, so the narrow pass must give up and
	// the wide pass must produce a correct labeling rather than wrapping two
	// unconnected cells onto one label.
	Ref<GridPathfinder2D> pathfinder;
	pathfinder.instantiate();
	const int side = 512;
	pathfinder->set_region(Rect2i(0, 0, side, side));

	PackedByteArray codes;
	codes.resize(int64_t(side) * int64_t(side));
	codes.fill(0);
	int64_t open_cells = 0;
	for (int y = 0; y < side; y++) {
		for (int x = 0; x < side; x++) {
			if (((x + y) & 1) == 0) {
				codes.write[int64_t(y) * side + x] = 10;
				open_cells++;
			}
		}
	}
	pathfinder->set_cost_codes(codes);
	REQUIRE(open_cells > 65535);

	// Every open cell is isolated: reachable from itself and from nothing else.
	CHECK(pathfinder->get_point_component(Vector2i(0, 0)) != 0);
	CHECK(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(0, 0)));
	CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(2, 0)));
	CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(1, 1)));
	CHECK(pathfinder->get_point_component(Vector2i(1, 0)) == 0);

	// No two of the sampled open cells may share a label.
	HashSet<int32_t> seen;
	int duplicates = 0;
	for (int y = 0; y < side; y += 7) {
		for (int x = (y % 2 == 0) ? 0 : 1; x < side; x += 2) {
			const int32_t label = pathfinder->get_point_component(Vector2i(x, y));
			if (label == 0 || seen.has(label)) {
				duplicates++;
			}
			seen.insert(label);
		}
	}
	CHECK(duplicates == 0);
	MESSAGE(vformat("distinct labels sampled past the 16-bit ceiling: %d", seen.size()));
}

TEST_CASE("[GridPathfinder2D] A cost-only edit keeps the labeling") {
	// Solidity and barriers are the only inputs to the labeling, so retuning
	// what a cell costs to walk must not throw it away. The region is large
	// enough that a rebuild is milliseconds and serving the cached labeling is
	// nanoseconds, which is what the timing below separates.
	const int side = 1000;
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, side, side));

	const uint64_t cold_started = OS::get_singleton()->get_ticks_usec();
	const int32_t label = pathfinder->get_point_component(Vector2i(0, 0));
	const uint64_t cold_us = OS::get_singleton()->get_ticks_usec() - cold_started;
	REQUIRE(label != 0);

	// A pure cost retune: 20 stays non-solid exactly as 10 was.
	PackedByteArray retune;
	retune.resize(16);
	retune.fill(20);
	pathfinder->update_cost_codes(Rect2i(10, 10, 4, 4), retune);
	const uint64_t warm_started = OS::get_singleton()->get_ticks_usec();
	CHECK(pathfinder->get_point_component(Vector2i(0, 0)) == label);
	const uint64_t warm_us = OS::get_singleton()->get_ticks_usec() - warm_started;

	MESSAGE(vformat("first labeling of %d cells: %d us; query after a cost-only edit: %d us",
			side * side, int(cold_us), int(warm_us)));
	CHECK_MESSAGE(warm_us * 10 < cold_us,
			vformat("a cost-only edit appears to have rebuilt the labeling (%d us against a %d us build)",
					int(warm_us), int(cold_us)));

	// A solidity edit in the same window must invalidate it.
	PackedByteArray seal;
	seal.resize(16);
	seal.fill(0);
	pathfinder->update_cost_codes(Rect2i(10, 10, 4, 4), seal);
	CHECK(pathfinder->get_point_component(Vector2i(11, 11)) == 0);
	CHECK(pathfinder->get_point_component(Vector2i(0, 0)) != 0);
}

TEST_CASE("[GridPathfinder2D] Repeated rebuilds do not drift") {
	Ref<GridPathfinder2D> pathfinder;
	pathfinder.instantiate();
	Ref<GridPathfinder2D> open_grid = make_open_region(Rect2i(0, 0, 128, 128));
	pathfinder = open_grid;
	for (int y = 0; y < 128; y++) {
		pathfinder->set_point_cost_code(Vector2i(64, y), 0);
	}
	CHECK_FALSE(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(127, 0)));

#ifdef DEBUG_ENABLED
	// Settle the storage, then flip a door a few hundred times: the frontier and
	// both label vectors are reused across rebuilds, so nothing may accumulate.
	for (int i = 0; i < 4; i++) {
		pathfinder->set_point_cost_code(Vector2i(64, 10), i % 2 == 0 ? 10 : 0);
		pathfinder->get_point_component(Vector2i(0, 0));
	}
	const uint64_t settled = Memory::get_mem_usage();
	for (int i = 0; i < 400; i++) {
		pathfinder->set_point_cost_code(Vector2i(64, 10), i % 2 == 0 ? 10 : 0);
		CHECK(pathfinder->is_reachable(Vector2i(0, 0), Vector2i(127, 0)) == (i % 2 == 0));
	}
	CHECK_MESSAGE(Memory::get_mem_usage() == settled,
			vformat("400 rebuilds drifted by %d bytes", int64_t(Memory::get_mem_usage()) - int64_t(settled)));
#endif
}

TEST_CASE("[GridPathfinder2D] Benchmark: rejecting an enclosed destination") {
	// The case reachability exists to kill: a destination sealed behind a wall,
	// where the search has no option but to spend the whole budget proving it.
	// The labeling answers the same question without expanding anything — but
	// the first query after an edit pays for a flood of the whole region, so
	// what it buys is a function of how many queries follow one edit.
	const int side = 200;
	Ref<GridPathfinder2D> pathfinder = make_open_region(Rect2i(0, 0, side, side));
	pathfinder->set_node_budget(FIXTURE_NODE_BUDGET);
	for (int y = 0; y < side; y++) {
		pathfinder->set_point_cost_code(Vector2i(side / 2, y), 0);
	}
	const Vector2i from(1, 1);
	const Vector2i to(side - 2, side - 2);

	uint64_t started = OS::get_singleton()->get_ticks_usec();
	pathfinder->get_point_path(from, to);
	const uint64_t search_us = OS::get_singleton()->get_ticks_usec() - started;
	CHECK(pathfinder->get_last_search_outcome() == GridPathfinder2D::OUTCOME_BUDGET_EXCEEDED);

	started = OS::get_singleton()->get_ticks_usec();
	const bool reachable = pathfinder->is_reachable(from, to);
	const uint64_t cold_us = OS::get_singleton()->get_ticks_usec() - started;
	CHECK_FALSE(reachable);

	started = OS::get_singleton()->get_ticks_usec();
	for (int i = 0; i < 1000; i++) {
		pathfinder->is_reachable(from, to);
	}
	const uint64_t warm_us = OS::get_singleton()->get_ticks_usec() - started;

	MESSAGE(vformat("search spends the budget to answer: %d us", int(search_us)));
	MESSAGE(vformat("first is_reachable, labeling %d cells: %d us", side * side, int(cold_us)));
	MESSAGE(vformat("1000 further is_reachable calls: %d us", int(warm_us)));

	// A thousand further rejections must stay far below one search.
	CHECK(warm_us < search_us);
}

} // namespace TestGridPathfinder2D
