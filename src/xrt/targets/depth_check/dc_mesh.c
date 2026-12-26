// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  displayxr-depth-check: the object rule (guide §2) on a mesh.
 *
 * The surface is sampled by AREA with the generator and the seed that
 * displayxr-common's robust_frame.h and the web SDK's model framing use, so a
 * model reads here as it frames there: 65536 points, 64-bit LCG, the
 * nearest-rank percentile. The fit (model units to metres on the glass) is the
 * web SDK's `fitScale` on the robust extent.
 *
 * Axes: y up, +z toward the viewer (glTF's front). The object turns about the
 * vertical axis through its pivot (area-weighted median x and z).
 */

#include "dc.h"

#include <cjson/cJSON.h>

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DC_SAMPLES 65536u
#define DC_SEED 0x9e3779b97f4a7c15ull
#define DC_TRIM_EXTENT 0.01
#define DC_FULL_BOX_CAP 0.9
#define DC_DEPTH_LIMIT 4.0
#define DC_PI 3.14159265358979323846

const char *const dc_mesh_rule_names[DC_MESH_RULE_COUNT] = {"third-of-range", "area-percentile-live",
                                                            "area-percentile-at-load", "third-of-range-sampled"};

static void
set_err(char *err, size_t n, const char *msg)
{
	if (err != NULL && n > 0) {
		snprintf(err, n, "%s", msg);
	}
}

void
dc_mesh_opts_default(struct dc_mesh_opts *o)
{
	o->margin = 0.8;
	o->mm_per_unit = 0.0;
	o->yaw_deg = 0.0;
	o->turn = 0;
	o->front = 1.0 / 3.0;
	o->trim = 0.05;
	o->shortcut = 0.75;
}

bool
dc_mesh_push(struct dc_mesh *m, const float a[3], const float b[3], const float c[3])
{
	if (m->count == m->cap) {
		const size_t cap = m->cap != 0 ? m->cap * 2 : 1024;
		float *t = (float *)realloc(m->tri, cap * 9 * sizeof(float));
		if (t == NULL) {
			return false;
		}
		m->tri = t;
		m->cap = cap;
	}
	float *d = m->tri + m->count * 9;
	memcpy(d, a, 3 * sizeof(float));
	memcpy(d + 3, b, 3 * sizeof(float));
	memcpy(d + 6, c, 3 * sizeof(float));
	m->count++;
	return true;
}

void
dc_mesh_free(struct dc_mesh *m)
{
	free(m->tri);
	memset(m, 0, sizeof(*m));
}


/*
 *
 * Shapes.
 *
 */

static void
push_quad(struct dc_mesh *m, const float a[3], const float b[3], const float c[3], const float d[3])
{
	dc_mesh_push(m, a, b, c);
	dc_mesh_push(m, a, c, d);
}

static void
shape_box(struct dc_mesh *m, double sx, double sy, double sz)
{
	const float x = (float)(sx * 0.5), y = (float)(sy * 0.5), z = (float)(sz * 0.5);
	const float v[8][3] = {{-x, -y, -z}, {x, -y, -z}, {x, y, -z}, {-x, y, -z},
	                       {-x, -y, z},  {x, -y, z},  {x, y, z},  {-x, y, z}};
	push_quad(m, v[4], v[5], v[6], v[7]); // front (+z)
	push_quad(m, v[1], v[0], v[3], v[2]); // back
	push_quad(m, v[0], v[4], v[7], v[3]); // left
	push_quad(m, v[5], v[1], v[2], v[6]); // right
	push_quad(m, v[7], v[6], v[2], v[3]); // top
	push_quad(m, v[0], v[1], v[5], v[4]); // bottom
}

static void
shape_ellipsoid(struct dc_mesh *m, double rx, double ry, double rz)
{
	const int nu = 96, nv = 48;
	for (int j = 0; j < nv; j++) {
		const double t0 = DC_PI * j / nv, t1 = DC_PI * (j + 1) / nv;
		for (int i = 0; i < nu; i++) {
			const double p0 = 2.0 * DC_PI * i / nu, p1 = 2.0 * DC_PI * (i + 1) / nu;
			float q[4][3];
			const double tt[4] = {t0, t0, t1, t1}, pp[4] = {p0, p1, p1, p0};
			for (int k = 0; k < 4; k++) {
				q[k][0] = (float)(rx * sin(tt[k]) * cos(pp[k]));
				q[k][1] = (float)(ry * cos(tt[k]));
				q[k][2] = (float)(rz * sin(tt[k]) * sin(pp[k]));
			}
			push_quad(m, q[0], q[1], q[2], q[3]);
		}
	}
}

/*
 * The mesh displayxr-common and the web SDK pin their sampler on: a bumpy
 * 16x16 grid, a thin tail to z = -3 and one zero-area triangle.
 */
static void
shape_parity(struct dc_mesh *m)
{
	float p[17 * 17][3];
	for (int i = 0; i <= 16; i++) {
		for (int j = 0; j <= 16; j++) {
			float *v = p[i * 17 + j];
			v[0] = (float)(i / 16.0 - 0.5);
			v[1] = (float)(j / 16.0 - 0.5);
			v[2] = (float)(((i * 7 + j * 3) % 11) / 32.0);
		}
	}
	for (int i = 0; i < 16; i++) {
		for (int j = 0; j < 16; j++) {
			const int a = i * 17 + j, b = a + 1, c = a + 17, e = c + 1;
			dc_mesh_push(m, p[a], p[c], p[b]);
			dc_mesh_push(m, p[b], p[c], p[e]);
		}
	}
	const float t[6][3] = {
	    {0, 0, 0},         {0.0078125f, 0, 0}, {0, 0, -3}, {0.25f, 0.25f, 0.25f}, {0.25f, 0.25f, 0.25f},
	    {0.5f, 0.5f, 0.5f}};
	dc_mesh_push(m, t[0], t[1], t[2]);
	dc_mesh_push(m, t[3], t[4], t[5]);
}

bool
dc_mesh_shape(const char *spec, struct dc_mesh *out, char *err, size_t err_len)
{
	memset(out, 0, sizeof(*out));
	double a = 1, b = 1, c = 1;
	if (strcmp(spec, "sphere") == 0) {
		shape_ellipsoid(out, 0.5, 0.5, 0.5);
	} else if (strcmp(spec, "cube") == 0) {
		shape_box(out, 1, 1, 1);
	} else if (strcmp(spec, "parity") == 0) {
		shape_parity(out);
	} else if (strcmp(spec, "slab") == 0) {
		shape_box(out, 1, 1, 0.02);
	} else if (sscanf(spec, "ellipsoid:%lf,%lf,%lf", &a, &b, &c) == 3 && a > 0 && b > 0 && c > 0) {
		shape_ellipsoid(out, a, b, c);
	} else if (sscanf(spec, "box:%lf,%lf,%lf", &a, &b, &c) == 3 && a > 0 && b > 0 && c > 0) {
		shape_box(out, a, b, c);
	} else {
		set_err(err, err_len, "unknown shape (sphere, cube, slab, ellipsoid:rx,ry,rz, box:x,y,z)");
		return false;
	}
	return out->count > 0;
}


/*
 *
 * OBJ.
 *
 */

static bool
load_obj(const char *text, struct dc_mesh *out, const char **why)
{
	float *v = NULL;
	size_t nv = 0, cap = 0;
	const char *p = text;
	while (*p != 0) {
		const char *eol = strchr(p, '\n');
		const size_t len = eol != NULL ? (size_t)(eol - p) : strlen(p);
		if (len > 2 && p[0] == 'v' && (p[1] == ' ' || p[1] == '\t')) {
			double x, y, z;
			if (sscanf(p + 2, "%lf %lf %lf", &x, &y, &z) == 3) {
				if (nv == cap) {
					cap = cap != 0 ? cap * 2 : 4096;
					float *t = (float *)realloc(v, cap * 3 * sizeof(float));
					if (t == NULL) {
						free(v);
						*why = "out of memory";
						return false;
					}
					v = t;
				}
				v[nv * 3] = (float)x;
				v[nv * 3 + 1] = (float)y;
				v[nv * 3 + 2] = (float)z;
				nv++;
			}
		} else if (len > 2 && p[0] == 'f' && (p[1] == ' ' || p[1] == '\t')) {
			long idx[64];
			int n = 0;
			const char *q = p + 2;
			const char *end = p + len;
			while (q < end && n < 64) {
				while (q < end && (*q == ' ' || *q == '\t' || *q == '\r')) {
					q++;
				}
				if (q >= end) {
					break;
				}
				char *stop = NULL;
				long i = strtol(q, &stop, 10);
				if (stop == q) {
					break;
				}
				i = i < 0 ? (long)nv + i : i - 1;
				idx[n++] = i;
				q = stop;
				while (q < end && *q != ' ' && *q != '\t') {
					q++; // the /vt/vn part
				}
			}
			for (int k = 1; k + 1 < n; k++) {
				const long i0 = idx[0], i1 = idx[k], i2 = idx[k + 1];
				if (i0 < 0 || i1 < 0 || i2 < 0 || (size_t)i0 >= nv || (size_t)i1 >= nv ||
				    (size_t)i2 >= nv) {
					continue;
				}
				dc_mesh_push(out, v + i0 * 3, v + i1 * 3, v + i2 * 3);
			}
		}
		if (eol == NULL) {
			break;
		}
		p = eol + 1;
	}
	free(v);
	if (out->count == 0) {
		*why = "no triangles in the OBJ file";
		return false;
	}
	return true;
}


/*
 *
 * glTF binary (.glb): static triangles, float positions, the node transforms
 * of the default scene. No skinning, no morph targets, no compression.
 *
 */

static void
mat_identity(double m[16])
{
	memset(m, 0, 16 * sizeof(double));
	m[0] = m[5] = m[10] = m[15] = 1.0;
}

// Column-major a * b.
static void
mat_mul(const double a[16], const double b[16], double r[16])
{
	double t[16];
	for (int c = 0; c < 4; c++) {
		for (int row = 0; row < 4; row++) {
			t[c * 4 + row] = a[row] * b[c * 4] + a[4 + row] * b[c * 4 + 1] + a[8 + row] * b[c * 4 + 2] +
			                 a[12 + row] * b[c * 4 + 3];
		}
	}
	memcpy(r, t, sizeof(t));
}

static double
json_num(const cJSON *o, const char *key, double def)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
	return cJSON_IsNumber(v) ? v->valuedouble : def;
}

static void
node_matrix(const cJSON *node, double m[16])
{
	mat_identity(m);
	const cJSON *mx = cJSON_GetObjectItemCaseSensitive(node, "matrix");
	if (cJSON_IsArray(mx) && cJSON_GetArraySize(mx) == 16) {
		for (int i = 0; i < 16; i++) {
			m[i] = cJSON_GetArrayItem(mx, i)->valuedouble;
		}
		return;
	}
	double t[3] = {0, 0, 0}, r[4] = {0, 0, 0, 1}, s[3] = {1, 1, 1};
	const cJSON *jt = cJSON_GetObjectItemCaseSensitive(node, "translation");
	const cJSON *jr = cJSON_GetObjectItemCaseSensitive(node, "rotation");
	const cJSON *js = cJSON_GetObjectItemCaseSensitive(node, "scale");
	for (int i = 0; i < 3 && cJSON_IsArray(jt) && cJSON_GetArraySize(jt) == 3; i++) {
		t[i] = cJSON_GetArrayItem(jt, i)->valuedouble;
	}
	for (int i = 0; i < 4 && cJSON_IsArray(jr) && cJSON_GetArraySize(jr) == 4; i++) {
		r[i] = cJSON_GetArrayItem(jr, i)->valuedouble;
	}
	for (int i = 0; i < 3 && cJSON_IsArray(js) && cJSON_GetArraySize(js) == 3; i++) {
		s[i] = cJSON_GetArrayItem(js, i)->valuedouble;
	}
	const double x = r[0], y = r[1], z = r[2], w = r[3];
	m[0] = (1 - 2 * (y * y + z * z)) * s[0];
	m[1] = (2 * (x * y + z * w)) * s[0];
	m[2] = (2 * (x * z - y * w)) * s[0];
	m[4] = (2 * (x * y - z * w)) * s[1];
	m[5] = (1 - 2 * (x * x + z * z)) * s[1];
	m[6] = (2 * (y * z + x * w)) * s[1];
	m[8] = (2 * (x * z + y * w)) * s[2];
	m[9] = (2 * (y * z - x * w)) * s[2];
	m[10] = (1 - 2 * (x * x + y * y)) * s[2];
	m[12] = t[0];
	m[13] = t[1];
	m[14] = t[2];
}

struct glb
{
	const cJSON *root;
	const uint8_t *bin;
	size_t bin_len;
	struct dc_mesh *out;
	const char *why;
	uint32_t skipped;
};

struct glb_view
{
	const uint8_t *data;
	size_t stride;
	size_t count;
	int component;
};

static bool
glb_accessor(struct glb *g, int index, const char *type, struct glb_view *out)
{
	const cJSON *acc = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(g->root, "accessors"), index);
	if (acc == NULL || cJSON_GetObjectItemCaseSensitive(acc, "sparse") != NULL) {
		return false;
	}
	const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(acc, "type");
	if (!cJSON_IsString(jtype) || strcmp(jtype->valuestring, type) != 0) {
		return false;
	}
	const cJSON *jbv = cJSON_GetObjectItemCaseSensitive(acc, "bufferView");
	if (!cJSON_IsNumber(jbv)) {
		return false;
	}
	const cJSON *bv = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(g->root, "bufferViews"), jbv->valueint);
	if (bv == NULL || json_num(bv, "buffer", 0) != 0 ||
	    cJSON_GetObjectItemCaseSensitive(bv, "extensions") != NULL) {
		return false; // an external buffer, or a compressed view
	}
	out->component = (int)json_num(acc, "componentType", 0);
	out->count = (size_t)json_num(acc, "count", 0);
	size_t esize;
	switch (out->component) {
	case 5121: esize = 1; break;
	case 5123: esize = 2; break;
	case 5125: esize = 4; break;
	case 5126: esize = 4; break;
	default: return false;
	}
	const size_t comps = strcmp(type, "VEC3") == 0 ? 3 : 1;
	const size_t off = (size_t)json_num(bv, "byteOffset", 0) + (size_t)json_num(acc, "byteOffset", 0);
	const size_t stride = (size_t)json_num(bv, "byteStride", 0);
	out->stride = stride != 0 ? stride : esize * comps;
	if (out->count == 0 || off + (out->count - 1) * out->stride + esize * comps > g->bin_len) {
		return false;
	}
	out->data = g->bin + off;
	return true;
}

static uint32_t
glb_index(const struct glb_view *v, size_t i)
{
	const uint8_t *p = v->data + i * v->stride;
	if (v->component == 5121) {
		return p[0];
	}
	if (v->component == 5123) {
		return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
	}
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void
glb_point(const struct glb_view *v, size_t i, const double m[16], float out[3])
{
	float p[3];
	memcpy(p, v->data + i * v->stride, sizeof(p));
	for (int r = 0; r < 3; r++) {
		out[r] = (float)(m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r]);
	}
}

static void
glb_mesh(struct glb *g, int mesh_index, const double m[16])
{
	const cJSON *mesh = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(g->root, "meshes"), mesh_index);
	const cJSON *prim;
	cJSON_ArrayForEach(prim, cJSON_GetObjectItemCaseSensitive(mesh, "primitives"))
	{
		// Only a compression extension changes where the positions are; a
		// material extension (variants, for one) leaves the geometry readable.
		const cJSON *pext = cJSON_GetObjectItemCaseSensitive(prim, "extensions");
		if (json_num(prim, "mode", 4) != 4 ||
		    cJSON_GetObjectItemCaseSensitive(pext, "KHR_draco_mesh_compression") != NULL) {
			g->skipped++;
			continue;
		}
		const cJSON *pos =
		    cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(prim, "attributes"), "POSITION");
		struct glb_view pv;
		if (!cJSON_IsNumber(pos) || !glb_accessor(g, pos->valueint, "VEC3", &pv) || pv.component != 5126) {
			g->skipped++;
			continue;
		}
		const cJSON *jidx = cJSON_GetObjectItemCaseSensitive(prim, "indices");
		struct glb_view iv;
		const bool indexed = cJSON_IsNumber(jidx);
		if (indexed && (!glb_accessor(g, jidx->valueint, "SCALAR", &iv) || iv.component == 5126)) {
			g->skipped++;
			continue;
		}
		const size_t n = (indexed ? iv.count : pv.count) / 3;
		for (size_t t = 0; t < n; t++) {
			float p[3][3];
			bool ok = true;
			for (int k = 0; k < 3; k++) {
				const size_t i = indexed ? glb_index(&iv, t * 3 + k) : t * 3 + k;
				if (i >= pv.count) {
					ok = false;
					break;
				}
				glb_point(&pv, i, m, p[k]);
			}
			if (ok) {
				dc_mesh_push(g->out, p[0], p[1], p[2]);
			}
		}
	}
}

static void
glb_node(struct glb *g, int index, const double parent[16], int depth)
{
	const cJSON *node = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(g->root, "nodes"), index);
	if (node == NULL || depth > 64) {
		return;
	}
	double local[16], world[16];
	node_matrix(node, local);
	mat_mul(parent, local, world);
	const cJSON *jm = cJSON_GetObjectItemCaseSensitive(node, "mesh");
	if (cJSON_IsNumber(jm)) {
		glb_mesh(g, jm->valueint, world);
	}
	const cJSON *child;
	cJSON_ArrayForEach(child, cJSON_GetObjectItemCaseSensitive(node, "children"))
	{
		if (cJSON_IsNumber(child)) {
			glb_node(g, child->valueint, world, depth + 1);
		}
	}
}

static uint32_t
rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool
load_glb(const uint8_t *d, size_t n, struct dc_mesh *out, const char **why)
{
	if (n < 20 || rd32(d) != 0x46546C67u || rd32(d + 4) != 2) {
		*why = "not a glTF 2 binary file";
		return false;
	}
	const size_t jlen = rd32(d + 12);
	if (rd32(d + 16) != 0x4E4F534Au || 20 + jlen > n) {
		*why = "bad GLB JSON chunk";
		return false;
	}
	struct glb g;
	memset(&g, 0, sizeof(g));
	g.out = out;
	size_t pos = 20 + jlen;
	if (pos + 8 <= n && rd32(d + pos + 4) == 0x004E4942u) {
		g.bin_len = rd32(d + pos);
		g.bin = d + pos + 8;
		if (pos + 8 + g.bin_len > n) {
			*why = "bad GLB binary chunk";
			return false;
		}
	}
	cJSON *root = cJSON_ParseWithLength((const char *)d + 20, jlen);
	if (root == NULL) {
		*why = "the GLB's JSON does not parse";
		return false;
	}
	g.root = root;
	double id[16];
	mat_identity(id);
	const cJSON *scenes = cJSON_GetObjectItemCaseSensitive(root, "scenes");
	const cJSON *scene = cJSON_GetArrayItem(scenes, (int)json_num(root, "scene", 0));
	if (scene != NULL) {
		const cJSON *jn;
		cJSON_ArrayForEach(jn, cJSON_GetObjectItemCaseSensitive(scene, "nodes"))
		{
			if (cJSON_IsNumber(jn)) {
				glb_node(&g, jn->valueint, id, 0);
			}
		}
	} else {
		const int count = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(root, "meshes"));
		for (int i = 0; i < count; i++) {
			glb_mesh(&g, i, id);
		}
	}
	cJSON_Delete(root);
	if (out->count == 0) {
		*why =
		    g.skipped > 0
		        ? "no readable triangles (compressed, quantized or non-triangle primitives are not supported)"
		        : "no triangles in the GLB file";
		return false;
	}
	if (g.skipped > 0) {
		fprintf(stderr, "note: %u primitive(s) skipped (compressed, quantized or not triangles)\n", g.skipped);
	}
	return true;
}

bool
dc_mesh_load(const char *path, struct dc_mesh *out, char *err, size_t err_len)
{
	memset(out, 0, sizeof(*out));
	size_t n = 0;
	uint8_t *d = dc_read_file(path, &n);
	if (d == NULL) {
		set_err(err, err_len, "cannot read the mesh file");
		return false;
	}
	const char *why = "unknown mesh format";
	bool ok;
	if (n >= 4 && rd32(d) == 0x46546C67u) {
		ok = load_glb(d, n, out, &why);
	} else {
		ok = load_obj((const char *)d, out, &why);
	}
	free(d);
	if (!ok) {
		dc_mesh_free(out);
		set_err(err, err_len, why);
	}
	return ok;
}


/*
 *
 * The frame: surface samples, pivot, fit.
 *
 */

struct dc_mesh_frame
{
	struct dc_geom geom;
	struct dc_mesh_opts opts;
	uint32_t n;
	double *x, *z; //!< samples, model units
	double *zr;    //!< scratch: depth along the view axis at one yaw
	double pivot_x, pivot_z;
	double scale;      //!< model units -> metres
	double glass_load; //!< the shortcut's plane read at opts.yaw_deg
	double cached_yaw; //!< the yaw zr holds, sorted
	bool cached;
};

static int
cmp_double(const void *a, const void *b)
{
	const double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : (x > y ? 1 : 0);
}

//! robust_frame.h's nearest-rank percentile of a sorted array.
static double
pct_sorted(const double *a, uint32_t n, double q)
{
	const float fi = (float)q * (float)(n - 1) + 0.5f;
	uint32_t i = fi > 0.0f ? (uint32_t)fi : 0u;
	if (i > n - 1) {
		i = n - 1;
	}
	return a[i];
}

static double
lcg_draw(uint64_t *s)
{
	*s = *s * 6364136223846793005ull + 1442695040888963407ull;
	return (double)(*s >> 11) * (1.0 / 9007199254740992.0);
}

static void
frame_sort_yaw(struct dc_mesh_frame *f, double yaw_deg)
{
	if (f->cached && f->cached_yaw == yaw_deg) {
		return;
	}
	const double a = yaw_deg * DC_PI / 180.0;
	const double c = cos(a), s = sin(a);
	for (uint32_t i = 0; i < f->n; i++) {
		// The object turned by yaw about the vertical axis through its pivot.
		f->zr[i] = f->pivot_z - s * (f->x[i] - f->pivot_x) + c * (f->z[i] - f->pivot_z);
	}
	qsort(f->zr, f->n, sizeof(double), cmp_double);
	f->cached = true;
	f->cached_yaw = yaw_deg;
}

struct dc_mesh_frame *
dc_mesh_frame_create(const struct dc_mesh *m, const struct dc_geom *g, const struct dc_mesh_opts *o)
{
	if (m == NULL || m->count == 0) {
		return NULL;
	}
	double *cum = (double *)malloc(m->count * sizeof(double));
	uint32_t *src = (uint32_t *)malloc(m->count * sizeof(uint32_t));
	struct dc_mesh_frame *f = (struct dc_mesh_frame *)calloc(1, sizeof(*f));
	double *y = (double *)malloc(DC_SAMPLES * sizeof(double));
	if (cum == NULL || src == NULL || f == NULL || y == NULL) {
		free(cum);
		free(src);
		free(f);
		free(y);
		return NULL;
	}
	f->geom = *g;
	f->opts = *o;
	f->n = DC_SAMPLES;
	f->x = (double *)malloc(DC_SAMPLES * sizeof(double));
	f->z = (double *)malloc(DC_SAMPLES * sizeof(double));
	f->zr = (double *)malloc(DC_SAMPLES * sizeof(double));

	// Triangles with area, their cumulative area, and the full box.
	double total = 0.0;
	size_t kept = 0;
	double bmin[3] = {INFINITY, INFINITY, INFINITY}, bmax[3] = {-INFINITY, -INFINITY, -INFINITY};
	for (size_t t = 0; t < m->count; t++) {
		const float *p = m->tri + t * 9;
		const float ux = p[3] - p[0], uy = p[4] - p[1], uz = p[5] - p[2];
		const float vx = p[6] - p[0], vy = p[7] - p[1], vz = p[8] - p[2];
		const float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
		const double area = 0.5 * (double)sqrtf(nx * nx + ny * ny + nz * nz);
		if (!(area > 0.0) || !isfinite(area)) {
			continue;
		}
		total += area;
		cum[kept] = total;
		src[kept] = (uint32_t)t;
		kept++;
		for (int k = 0; k < 9; k++) {
			bmin[k % 3] = fmin(bmin[k % 3], (double)p[k]);
			bmax[k % 3] = fmax(bmax[k % 3], (double)p[k]);
		}
	}
	if (f->x == NULL || f->z == NULL || f->zr == NULL || kept == 0 || !(total > 0.0)) {
		free(cum);
		free(src);
		free(y);
		dc_mesh_frame_destroy(f);
		return NULL;
	}

	uint64_t seed = DC_SEED;
	for (uint32_t s = 0; s < DC_SAMPLES; s++) {
		const double r = lcg_draw(&seed) * total;
		size_t lo = 0, hi = kept;
		while (lo < hi) {
			const size_t mid = (lo + hi) / 2;
			if (cum[mid] < r) {
				lo = mid + 1;
			} else {
				hi = mid;
			}
		}
		const float *p = m->tri + (size_t)src[lo < kept ? lo : kept - 1] * 9;
		float u = (float)lcg_draw(&seed);
		float v = (float)lcg_draw(&seed);
		if (u + v > 1.0f) {
			u = 1.0f - u;
			v = 1.0f - v;
		}
		f->x[s] = (double)(p[0] + u * (p[3] - p[0]) + v * (p[6] - p[0]));
		y[s] = (double)(p[1] + u * (p[4] - p[1]) + v * (p[7] - p[1]));
		f->z[s] = (double)(p[2] + u * (p[5] - p[2]) + v * (p[8] - p[2]));
	}
	free(cum);
	free(src);

	// Pivot (median x and z) and the trimmed extents, on sorted copies.
	double *sx = (double *)malloc(DC_SAMPLES * sizeof(double));
	double *sz = (double *)malloc(DC_SAMPLES * sizeof(double));
	if (sx == NULL || sz == NULL) {
		free(sx);
		free(sz);
		free(y);
		dc_mesh_frame_destroy(f);
		return NULL;
	}
	memcpy(sx, f->x, DC_SAMPLES * sizeof(double));
	memcpy(sz, f->z, DC_SAMPLES * sizeof(double));
	qsort(sx, DC_SAMPLES, sizeof(double), cmp_double);
	qsort(sz, DC_SAMPLES, sizeof(double), cmp_double);
	qsort(y, DC_SAMPLES, sizeof(double), cmp_double);
	f->pivot_x = pct_sorted(sx, DC_SAMPLES, 0.5);
	f->pivot_z = pct_sorted(sz, DC_SAMPLES, 0.5);
	const double centre[3] = {f->pivot_x, 0.5 * (bmin[1] + bmax[1]), f->pivot_z};
	const double *sorted[3] = {sx, y, sz};
	double ext[3];
	const double fill = o->margin > 0.0 ? o->margin : 0.8;
	for (int i = 0; i < 3; i++) {
		const double trimmed = fmax(pct_sorted(sorted[i], DC_SAMPLES, 1.0 - DC_TRIM_EXTENT) -
		                                pct_sorted(sorted[i], DC_SAMPLES, DC_TRIM_EXTENT),
		                            1e-6);
		const double sym_full = 2.0 * fmax(fabs(bmax[i] - centre[i]), fabs(centre[i] - bmin[i]));
		ext[i] = fmax(trimmed, sym_full * fill / DC_FULL_BOX_CAP);
	}
	free(sx);
	free(sz);
	free(y);

	if (o->mm_per_unit > 0.0) {
		f->scale = o->mm_per_unit * 1e-3;
	} else {
		// The web SDK's fitScale: 'contain', the swept width, the depth backstop.
		const double vh = g->height_m, vw = g->width_m;
		double s = fmin(fill * vh / fmax(ext[1], 1e-6), fill * vw / fmax(hypot(ext[0], ext[2]), 1e-6));
		const double sdepth = DC_DEPTH_LIMIT * vh / fmax(ext[2], 1e-6);
		f->scale = sdepth < s ? sdepth : s;
	}

	frame_sort_yaw(f, o->yaw_deg);
	f->glass_load = pct_sorted(f->zr, f->n, o->shortcut);
	return f;
}

void
dc_mesh_frame_destroy(struct dc_mesh_frame *f)
{
	if (f == NULL) {
		return;
	}
	free(f->x);
	free(f->z);
	free(f->zr);
	free(f);
}

double
dc_mesh_frame_scale(const struct dc_mesh_frame *f)
{
	return f->scale;
}

double
dc_mesh_frame_glass_from_origin(struct dc_mesh_frame *f, double yaw_deg)
{
	struct dc_mesh_eval e;
	dc_mesh_frame_eval(f, DC_MESH_RULE_THIRD_SAMPLED, yaw_deg, &e);
	const double a = yaw_deg * DC_PI / 180.0;
	// eval measures about the pivot; the ports measure about the model's origin.
	return e.glass - f->pivot_z - sin(a) * f->pivot_x + cos(a) * f->pivot_z;
}

double
dc_mesh_frame_depth_range(struct dc_mesh_frame *f, double yaw_deg)
{
	frame_sort_yaw(f, yaw_deg);
	return pct_sorted(f->zr, f->n, 1.0 - f->opts.trim) - pct_sorted(f->zr, f->n, f->opts.trim);
}

void
dc_mesh_frame_eval(struct dc_mesh_frame *f, enum dc_mesh_rule rule, double yaw_deg, struct dc_mesh_eval *out)
{
	memset(out, 0, sizeof(*out));
	frame_sort_yaw(f, yaw_deg);
	const double lo = pct_sorted(f->zr, f->n, f->opts.trim);
	const double hi = pct_sorted(f->zr, f->n, 1.0 - f->opts.trim);
	double glass;
	switch (rule) {
	case DC_MESH_RULE_THIRD: glass = hi - (hi - lo) * f->opts.front; break;
	case DC_MESH_RULE_AREA_LIVE: glass = pct_sorted(f->zr, f->n, f->opts.shortcut); break;
	case DC_MESH_RULE_THIRD_SAMPLED: {
		// The same rule from the first samples drawn, unsorted as drawn.
		const uint32_t k = f->n < DC_MESH_SAMPLED_COUNT ? f->n : DC_MESH_SAMPLED_COUNT;
		double sub[DC_MESH_SAMPLED_COUNT];
		const double ang = yaw_deg * DC_PI / 180.0;
		const double c = cos(ang), s = sin(ang);
		for (uint32_t i = 0; i < k; i++) {
			sub[i] = f->pivot_z - s * (f->x[i] - f->pivot_x) + c * (f->z[i] - f->pivot_z);
		}
		qsort(sub, k, sizeof(double), cmp_double);
		const double slo = pct_sorted(sub, k, f->opts.trim);
		const double shi = pct_sorted(sub, k, 1.0 - f->opts.trim);
		glass = shi - (shi - slo) * f->opts.front;
		break;
	}
	default: glass = f->glass_load; break;
	}
	out->glass = glass;
	out->range_share = hi > lo ? (hi - glass) / (hi - lo) : 0.0;

	// zr is sorted: the samples in front are the tail above the glass.
	uint32_t a = 0, b = f->n;
	while (a < b) {
		const uint32_t mid = (a + b) / 2;
		if (f->zr[mid] <= glass) {
			a = mid + 1;
		} else {
			b = mid;
		}
	}
	out->area_share = (double)(f->n - a) / (double)f->n;

	double *zf = (double *)malloc(f->n * sizeof(double));
	if (zf == NULL) {
		return;
	}
	for (uint32_t i = 0; i < f->n; i++) {
		zf[i] = (f->zr[i] - glass) * f->scale;
	}
	dc_amount_from_z(zf, f->n, &f->geom, &out->amount);
	free(zf);
}

bool
dc_mesh_report(struct dc_out *o,
               const char *name,
               const struct dc_mesh *m,
               const struct dc_geom *g,
               const struct dc_mesh_opts *opts)
{
	struct dc_mesh_frame *f = dc_mesh_frame_create(m, g, opts);
	if (f == NULL) {
		return false;
	}
	for (int r = 0; r < DC_MESH_RULE_COUNT; r++) {
		char title[512];
		snprintf(title, sizeof(title), "%s [%s]", name, dc_mesh_rule_names[r]);
		dc_out_result(o, "mesh", title);
		struct dc_mesh_eval e;
		dc_mesh_frame_eval(f, (enum dc_mesh_rule)r, opts->yaw_deg, &e);
		dc_out_group(o, "object");
		dc_out_int(o, "triangles", (long)m->count);
		dc_out_num(o, "mm_per_unit", f->scale * 1e3, 3);
		dc_out_num(o, "depth_range_mm", dc_mesh_frame_depth_range(f, opts->yaw_deg) * f->scale * 1e3, 1);
		dc_out_group(o, "glass");
		dc_out_str(o, "rule", dc_mesh_rule_names[r]);
		dc_out_num(o, "yaw_deg", opts->yaw_deg, 1);
		dc_out_num(o, "range_share_front", e.range_share, 3);
		dc_out_num(o, "area_share_front", e.area_share, 3);
		dc_out_amount(o, "amount", &e.amount, g);

		if (opts->turn > 0) {
			double rs_min = INFINITY, rs_max = -INFINITY, rs_sum = 0.0;
			double as_min = INFINITY, as_max = -INFINITY;
			double worst_front = -1.0, worst_front_yaw = 0.0, worst_behind = -1.0, worst_behind_yaw = 0.0;
			struct dc_amount worst;
			memset(&worst, 0, sizeof(worst));
			for (uint32_t k = 0; k < opts->turn; k++) {
				const double yaw = opts->yaw_deg + 360.0 * (double)k / (double)opts->turn;
				struct dc_mesh_eval t;
				dc_mesh_frame_eval(f, (enum dc_mesh_rule)r, yaw, &t);
				rs_min = fmin(rs_min, t.range_share);
				rs_max = fmax(rs_max, t.range_share);
				rs_sum += t.range_share;
				as_min = fmin(as_min, t.area_share);
				as_max = fmax(as_max, t.area_share);
				if (t.amount.front_mm > worst_front) {
					worst_front = t.amount.front_mm;
					worst_front_yaw = yaw;
					worst.front_mm = t.amount.front_mm;
					worst.front_max_mm = t.amount.front_max_mm;
					worst.front_diopters = t.amount.front_diopters;
					worst.front_depth_mm = t.amount.front_depth_mm;
				}
				if (t.amount.behind_mm > worst_behind) {
					worst_behind = t.amount.behind_mm;
					worst_behind_yaw = yaw;
					worst.behind_mm = t.amount.behind_mm;
					worst.behind_max_mm = t.amount.behind_max_mm;
					worst.behind_diopters = t.amount.behind_diopters;
					worst.behind_depth_mm = t.amount.behind_depth_mm;
				}
			}
			worst.valid = true;
			worst.total_mm = worst.front_mm + worst.behind_mm;
			worst.share_front = as_max;
			dc_out_group(o, "turn");
			dc_out_int(o, "steps", (long)opts->turn);
			dc_out_num(o, "range_share_front_min", rs_min, 3);
			dc_out_num(o, "range_share_front_mean", rs_sum / (double)opts->turn, 3);
			dc_out_num(o, "range_share_front_max", rs_max, 3);
			dc_out_num(o, "area_share_front_min", as_min, 3);
			dc_out_num(o, "area_share_front_max", as_max, 3);
			dc_out_num(o, "worst_front_yaw_deg", fmod(worst_front_yaw, 360.0), 1);
			dc_out_num(o, "worst_behind_yaw_deg", fmod(worst_behind_yaw, 360.0), 1);
			dc_out_amount(o, "amount_worst", &worst, g);
		}
		dc_out_result_end(o);
	}
	dc_mesh_frame_destroy(f);
	return true;
}
