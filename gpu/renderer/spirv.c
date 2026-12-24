// SPDX-License-Identifier: GPL-3.0-or-later
// From linoxs (gpu/spirv.c), whose owner allows its use here under this licence (24 Dec 2026).
/*
 * A change to fragment shaders that Metal needs (docs/gpu.md).
 *
 * Mesa uploads a texture from a buffer by drawing it, with a shader of its own
 * whose outputs are always declared as floats. For a picture of integers it
 * puts the integers' bits into them. Vulkan leaves open what comes of that;
 * most GPUs pass the bits on, Metal draws nothing. So an output that goes to a
 * picture of integers becomes one of integers, and what is stored there is
 * cast back, bit by bit.
 *
 * The code is a program's: nothing in it is believed.
 */
#include <stdlib.h>
#include <string.h>

#include "gpu.h"

enum { OP_ENTRY = 15, OP_TYPE_INT = 21, OP_TYPE_FLOAT, OP_TYPE_VECTOR, OP_TYPE_POINTER = 32, OP_FUNCTION = 54,
       OP_VARIABLE = 59, OP_STORE = 62, OP_NAME = 5, OP_DECORATE = 71, OP_BITCAST = 124,
       FRAGMENT = 4, OUTPUT = 3, LOCATION = 30, INDEX = 32, HEADER = 5, OUTPUTS = 8 };

struct out {
	uint32_t *w;
	size_t n;
};

static void add(struct out *o, const uint32_t *w, size_t n)
{
	memcpy(o->w + o->n, w, n * 4);
	o->n += n;
}
#define ADD(o, op, ...) do { \
	uint32_t a_[] = { 0, __VA_ARGS__ }; \
	a_[0] = (uint32_t)(sizeof(a_) / 4) << 16 | (op); \
	add(o, a_, sizeof(a_) / 4); } while (0)

/* Each instruction at I, its opcode and length; ends at what is not one */
#define EACH(w, n, i, op, len) \
	for (size_t i = HEADER, len; i < (n) && (len = (w)[i] >> 16) && len <= (n) - i; i += len) \
		for (uint32_t op = (w)[i] & 0xffff, once_ = 1; once_; once_ = 0)

/* May a shader need the change? So only few have to be kept. */
int spirv_casts(const uint32_t *w, size_t n)
{
	int fragment = 0, cast = 0;

	if (n < HEADER || w[0] != 0x07230203)
		return 0;
	EACH(w, n, i, op, len) {
		fragment |= op == OP_ENTRY && len > 1 && w[i + 1] == FRAGMENT;
		cast |= op == OP_BITCAST;
	}
	return fragment && cast;
}

/*
 * KIND: for each output 0, or 'i' or 'u' if it goes to a picture of (unsigned)
 * integers. Returns the changed code, *N words, or NULL if nothing is to be
 * changed or it is not as Mesa writes it.
 */
uint32_t *spirv_integers(const uint32_t *w, size_t *n, const char kind[8])
{
	uint32_t f32 = 0, vec = 0, ptr = 0, bound, next;
	uint32_t ints[2] = { 0 }, vecs[2] = { 0 }, ptrs[2] = { 0 };	/* signed, unsigned */
	uint32_t var[OUTPUTS] = { 0 };
	int used[2] = { 0 }, any = 0;
	size_t end = HEADER, function = 0, stores = 0;
	struct out o = { 0 };

	if (*n < HEADER || w[0] != 0x07230203 || w[3] > 1u << 22)
		return NULL;
	next = bound = w[3];
	uint8_t *at = calloc(bound + 1, 1);	/* by id: location + 1 */
	uint8_t *second = calloc(bound + 1, 1);	/* a second colour for blending */
	if (!at || !second)
		goto out;
	EACH(w, *n, i, op, len) {
		const uint32_t *a = w + i;
		end = i + len;
		if (op == OP_DECORATE && len == 4 && a[1] < bound) {
			if (a[2] == LOCATION && a[3] < OUTPUTS)
				at[a[1]] = (uint8_t)(a[3] + 1);
			if (a[2] == INDEX && a[3])
				second[a[1]] = 1;
		} else if (op == OP_TYPE_FLOAT && len >= 3 && a[2] == 32)
			f32 = a[1];
		else if (op == OP_TYPE_INT && len == 4 && a[2] == 32)
			ints[!a[3]] = a[1];
		else if (op == OP_TYPE_VECTOR && len == 4 && a[3] == 4) {
			if (a[2] == f32)
				vec = a[1];
			for (int u = 0; u < 2; u++)
				if (ints[u] && a[2] == ints[u])
					vecs[u] = a[1];
		} else if (op == OP_TYPE_POINTER && len == 4 && a[2] == OUTPUT) {
			if (vec && a[3] == vec)
				ptr = a[1];
			for (int u = 0; u < 2; u++)
				if (vecs[u] && a[3] == vecs[u])
					ptrs[u] = a[1];
		} else if (op == OP_VARIABLE && len == 4 && a[3] == OUTPUT && ptr && a[1] == ptr && a[2] < bound &&
			   at[a[2]] && !second[a[2]] && kind[at[a[2]] - 1]) {
			int l = at[a[2]] - 1;
			if (var[l])
				goto out;
			var[l] = a[2];
			used[kind[l] == 'u'] = any = 1;
		} else if (op == OP_FUNCTION && !function)
			function = i;
		else if (op == OP_STORE)
			stores++;
	}
	if (!any || end != *n || !function)
		goto out;
	/* Such a variable is only stored to, as a whole: else leave it all alone */
	EACH(w, *n, i, op, len) {
		if (i < function)
			continue;
		for (size_t k = 1; k < len; k++)
			for (int l = 0; l < OUTPUTS; l++)
				if (var[l] && w[i + k] == var[l] && !(op == OP_STORE && k == 1 && len >= 3) &&
				    op != 43 /* a constant's value */)
					goto out;
	}
	o.w = malloc((*n + stores * 4 + OUTPUTS * 4 + 24) * 4);
	if (!o.w)
		goto out;
	add(&o, w, HEADER);
	EACH(w, *n, i, op, len) {
		const uint32_t *a = w + i;
		int l = OUTPUTS;

		if (i == function) {
			/* After all types, those that are missing, and the variables */
			for (int u = 0; u < 2; u++) {
				if (!used[u])
					continue;
				if (!ints[u])
					ADD(&o, OP_TYPE_INT, ints[u] = next++, 32, !u);
				if (!vecs[u])
					ADD(&o, OP_TYPE_VECTOR, vecs[u] = next++, ints[u], 4);
				if (!ptrs[u])
					ADD(&o, OP_TYPE_POINTER, ptrs[u] = next++, OUTPUT, vecs[u]);
			}
			for (int v = 0; v < OUTPUTS; v++)
				if (var[v])
					ADD(&o, OP_VARIABLE, ptrs[kind[v] == 'u'], var[v], OUTPUT);
		}
		if (op == OP_VARIABLE && len == 4 && i < function)
			for (l = 0; l < OUTPUTS && !(var[l] && a[2] == var[l]); l++)
				;
		if (l < OUTPUTS)
			continue;
		if (op == OP_STORE && len >= 3)
			for (l = 0; l < OUTPUTS && !(var[l] && a[1] == var[l]); l++)
				;
		if (l < OUTPUTS) {
			ADD(&o, OP_BITCAST, vecs[kind[l] == 'u'], next, a[2]);
			add(&o, a, len);
			o.w[o.n - len + 2] = next++;
		} else
			add(&o, a, len);
	}
	o.w[3] = next;
	*n = o.n;
out:
	free(at);
	free(second);
	return o.w;
}
