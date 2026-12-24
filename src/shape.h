#pragma once
// 液态形状几何 + 阻尼弹簧（对齐原版 ui/shape.py 与 ui/anim.py）
#include <windows.h>
#include <d2d1.h>

#include <cmath>
#include <vector>

#include "pet.h"   // Spring（阻尼弹簧）

struct Pt { float x = 0.0f, y = 0.0f; };

enum { EDGE_TOP = 0, EDGE_BOTTOM = 1, EDGE_LEFT = 2, EDGE_RIGHT = 3 };
constexpr float SHAPE_K = 0.5523f;

float smoothf(float t);

Pt edgeMapPt(int edge, float line, float u, float v);
void edgeCorners(int edge, bool out[4]);   // tl, tr, br, bl

ID2D1PathGeometry* makeBodyPath(ID2D1Factory* f, float x, float y, float w, float h, const float radii[4]);
ID2D1PathGeometry* makeAnchoredPath(ID2D1Factory* f, float x, float y, float w, float h, int edge, float fillet,
                                     float radius);
std::vector<Pt> bodyPoints(float x, float y, float w, float h, const float radii[4], float step);
std::vector<Pt> deformPts(const std::vector<Pt>& pts, float cx, float cy, float vx, float vy, float halfExtent,
                          float wavePk, int waveEdge, double tt);
void pokePts(std::vector<Pt>& pts, float amp, int edge, float u0, float sig, float nearLine, float depth);
ID2D1PathGeometry* makePolyPath(ID2D1Factory* f, const std::vector<Pt>& pts);
ID2D1PathGeometry* makeNeckPath(ID2D1Factory* f, int edge, float line, float c, float length, float gap, float t,
                                float strength, float fillet, float corner);
ID2D1PathGeometry* makeDripPath(ID2D1Factory* f, int edge, float line, float c, float r);
ID2D1PathGeometry* geoUnion(ID2D1Factory* f, ID2D1Geometry* a, ID2D1Geometry* b);