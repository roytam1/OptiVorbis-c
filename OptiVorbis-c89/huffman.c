/* Vorbis Huffman tree construction, decoding and codeword assignment. */
#include "ov.h"

void ht_init(HTree *t)
{
	t->nodes = NULL;
	t->count = 0;
	t->cap = 0;
	t->root = -1;
}

void ht_free(HTree *t)
{
	free(t->nodes);
	t->nodes = NULL;
	t->count = 0;
	t->cap = 0;
	t->root = -1;
}

static int ht_new_node(HTree *t)
{
	HNode *n;

	if (t->count >= t->cap) {
		size_t cap = t->cap ? t->cap * 2 : 64;
		t->nodes = (HNode *)ov_realloc(t->nodes, cap * sizeof(HNode));
		t->cap = cap;
	}
	n = &t->nodes[t->count];
	n->left = -1;
	n->right = -1;
	n->entry = -1;
	return (int)t->count++;
}

/* Finds the leftmost free leaf at the given depth. The returned codeword is
 * in MSB-first bit order, as described by the Vorbis specification. */
static int ht_leftmost_free(HTree *t, int node, unsigned depth, u32 cw,
                            int *leaf_out, u32 *code_out)
{
	int child;

	if (t->nodes[node].entry >= 0)
		return 0;
	if (depth == 0) {
		if (t->nodes[node].left < 0 && t->nodes[node].right < 0) {
			*leaf_out = node;
			*code_out = cw;
			return 1;
		}
		return 0;
	}

	child = t->nodes[node].left;
	if (child < 0) {
		child = ht_new_node(t);
		t->nodes[node].left = child;
	}
	if (ht_leftmost_free(t, child, depth - 1, cw, leaf_out, code_out))
		return 1;

	child = t->nodes[node].right;
	if (child < 0) {
		child = ht_new_node(t);
		t->nodes[node].right = child;
	}
	return ht_leftmost_free(t, child, depth - 1,
	                        cw | (1u << (depth - 1)), leaf_out, code_out);
}

static u32 reverse32(u32 v)
{
	u32 r = 0;
	int i;

	for (i = 0; i < 32; i++) {
		r = (r << 1) | (v & 1u);
		v >>= 1;
	}
	return r;
}

static u32 final_codeword(u32 cw, unsigned depth)
{
	if (depth == 0)
		return 0;
	if (depth >= 32)
		return reverse32(cw);
	return reverse32(cw << (32 - depth));
}

int ht_build(HTree *t, const u8 *lengths, size_t n, OVErr *err)
{
	size_t i;

	ht_init(t);
	t->root = ht_new_node(t);

	/* Single-entry codebooks are handled specially: any single bit decodes
	 * to entry zero, as documented by OptiVorbis. */
	if (n == 1 && lengths[0] == 1) {
		int l = ht_new_node(t);
		int r = ht_new_node(t);
		t->nodes[t->root].left = l;
		t->nodes[t->root].right = r;
		t->nodes[l].entry = 0;
		t->nodes[r].entry = 0;
		return 0;
	}

	for (i = 0; i < n; i++) {
		unsigned len = lengths[i];
		int leaf;
		u32 cw;

		if (len == 0)
			continue;
		if (len > 32)
			ov_throw(err, OVE_GENERIC,
			         "A codeword length exceeded the 32 bits limit");
		if (!ht_leftmost_free(t, t->root, len, 0, &leaf, &cw))
			ov_throw(err, OVE_GENERIC,
			         "The codeword lengths list described an overspecified Huffman tree");
		t->nodes[leaf].entry = (int)i;
	}
	return 0;
}

int ht_build_codewords(HTree *t, const u8 *lengths, size_t n,
                       HCodeword *out, OVErr *err)
{
	size_t i;

	ht_init(t);
	t->root = ht_new_node(t);

	for (i = 0; i < n; i++)
		out[i].len = 0;

	for (i = 0; i < n; i++) {
		unsigned len = lengths[i];
		int leaf;
		u32 cw;

		if (len == 0)
			continue;
		if (len > 32)
			ov_throw(err, OVE_GENERIC,
			         "A codeword length exceeded the 32 bits limit");
		if (!ht_leftmost_free(t, t->root, len, 0, &leaf, &cw))
			ov_throw(err, OVE_GENERIC,
			         "The codeword lengths list described an overspecified Huffman tree");
		t->nodes[leaf].entry = (int)i;
		out[i].code = final_codeword(cw, len);
		out[i].len = (u8)len;
	}
	return 0;
}

int ht_decode_entry(HTree *t, BitReader *br)
{
	int node = t->root;

	for (;;) {
		int bit;
		int next;

		if (node < 0)
			ov_throw(br->err, OVE_GENERIC,
			         "An attempt to use an underspecified region of the codebook Huffman tree was made");
		if (t->nodes[node].entry >= 0)
			return t->nodes[node].entry;
		bit = br_read_flag(br);
		next = bit ? t->nodes[node].right : t->nodes[node].left;
		node = next;
	}
}
