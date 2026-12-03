// Geometry correction: precise vertex positions keyed by their integer value.
//
// Every RTPS/RTPT output is recorded in a hash table keyed by the packed
// 16:16 screen XY the game sees. When the GPU later receives a vertex with
// the same packed value it substitutes the sub-pixel position and the
// view-space depth (used for perspective-correct texturing). Keying by value
// keeps this independent of how the game moves the data through registers
// and memory between the GTE and the GPU.
//
// Several projected points can share one integer screen position (a near
// and a far vertex lining up), so the table keeps every candidate with its
// projection order, and a polygon takes the set of candidates that were
// projected closest together: vertices of one polygon come from one batch
// of GTE work.
#pragma once
#include <cstdint>

struct PgxpVert {
    float x = 0, y = 0, w = 1;
    float tol = 1.5f;       // how far the GTE's integer result may lie from x, y
    bool valid = false;     // sub-pixel position/depth usable
    bool gte = false;       // produced by a GTE perspective transform (3D)
    bool alias = false;     // filed under the guard-band squeezed XY (x, y lie off that pixel)
    bool squeezable = false;   // sx, sy, sw: where to draw this point once the game squeezed it
    float sx = 0, sy = 0, sw = 0;   // true sub-pixel position and signed depth (mirrored where sw < 0)
    uint32_t seq = 0;       // projection order
};

uint32_t pgxp_record(int16_t x, int16_t y, const PgxpVert& p);   // returns the projection's seq
// DD2's polygon renderers slide every corner outside the guard band
// (x 660 / -340, y 370 / -130) towards the screen centre before writing it
// into the packet: a screen position no projection produced, so the corner
// lost its depth and the polygon fell back to affine texturing (near walls
// and road swapped between bent and straight texture as the clip came and
// went). The projection is filed again under the squeezed XY, same seq.
void pgxp_record_alias(int16_t x, int16_t y, const PgxpVert& p);
// Polygons: the projections the game fed to NCLIP/AVSZ for one polygon,
// keyed by its screen vertices. Exact where the per-vertex table is
// ambiguous (distant geometry puts many points on one pixel).
void pgxp_poly_record(const uint32_t* xy, const PgxpVert* v, int n);
// The same polygon as the game will write it, its corners squeezed onto the
// guard band (gte.cpp): keyed by every non-degenerate three of its corners,
// since two of them can land on one point.
void pgxp_poly_record_squeezed(const uint32_t* xy, const PgxpVert* v, int n);
// Fills out[i] for each vertex found in a recorded polygon; returns how many.
int pgxp_poly_lookup(const uint32_t* xy, int n, PgxpVert* out, bool* found);
PgxpVert pgxp_lookup_value(uint32_t packed_xy);              // most recent candidate
int pgxp_candidates(uint32_t packed_xy, PgxpVert* out, int max);
// Pick one candidate per vertex (index into each list, -1 = none) so that
// the chosen projections are as close together in time as possible.
void pgxp_pick(const PgxpVert* const* cand, const int* n, int verts, int* pick);
// Exact: the projection behind a screen XY the game stored with SWC2 (most
// renderers write SXY straight into the GPU packet), keyed by RAM address.
// A lookup only succeeds while the word still holds that value.
void pgxp_addr_store(uint32_t addr, uint32_t value, const PgxpVert& v);
bool pgxp_addr_lookup(uint32_t addr, uint32_t value, PgxpVert* out);
void pgxp_new_frame();
// Screen position shared by every polygon at this integer vertex: polygons
// that share a corner must put it in the same place, or the seam between
// them cracks open. 1 = the projections made for the current display list
// agree; 2 = several different points landed on this pixel (x, y = their
// average); 0 = none from the current list (x, y untouched).
int pgxp_shared_pos(uint32_t packed_xy, float* x, float* y);
// Exact corners: the same world point projected by two neighbouring objects
// differs by hundredths of a pixel, enough for hairline seams at 8x. Moves
// (x, y) to the earliest projection of the current list within 0.25 px of it.
void pgxp_snap(uint32_t packed_xy, float* x, float* y);
void pgxp_list_done();   // a display list built from the projections so far was drawn
double pgxp_ws_scale();
void pgxp_set_ws_scale(double s);
