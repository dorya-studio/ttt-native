/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * stage_vertex.inc -- the stage meshes' vertex program (one VU1 mesh record: a header and a
 * triangle strip of n vertices -> the GIF packet of the record), in the subset of C and Metal
 * Shading Language that both compile (scalar 32-bit words, structs by value, no pointers here).
 *
 * Clean-room implementation (owner-approved two-person process, 2026-11-22): written only from
 * the functional specification "the stage vertex program and the character skinning programs"
 * (part A, sections 1.1 and 2) and its synthetic test vectors; the implementer did not read the
 * code this replaces or the game's microcode. Section numbers below refer to that specification.
 *
 * The host defines, before including this text:
 *   sp_u32               a 32-bit unsigned type;
 *   SPF                  the function qualifier;
 *   SP_ARGS, SP_PASS     the context parameters every function takes, and passing them on;
 *   SP_RG(i)             word i of the register file (RcVu0: VF0-31 as words 0-127, ACC, then
 *                        the integer and control registers from word 132);
 *   SP_LD(w), SP_ST(w,v) data memory word w (0-4095; the image from word 0, output from word 1048);
 *   SP_CLZ(x)            leading zeros of a nonzero word;
 *   sp_mul, sp_add, sp_sub, sp_div, sp_erleng, sp_eatan
 *                        arithmetic model A (section 1.1): clamped and guarded multiply, add and
 *                        subtract, DIV, ERLENG, the EFU arctangents (selector 0x74 / 0x75);
 *   SP_ONLY_MODE         (optional) the mode index this build computes; records of another mode
 *                        answer 2 without writing anything.
 */

#define SP_SIGN 0x80000000u
#define SP_FMAX 0x7F7FFFFFu
#define SP_ONE 0x3F800000u
#define SP_ALL 0xFFFFFFFFu

/* The register file (section 2.1). */
#define SP_VF(n, l) SP_RG(4u * (n) + (l))
#define SP_REG_I SP_RG(153u)
#define SP_REG_VI12 SP_RG(144u)
#define SP_REG_VI13 SP_RG(145u)

/* ---- integer-defined operations of model A ------------------------------------------------ */

/* MAX and MIN on sign-magnitude order: a negative word s|m sorts as -m - 1 (so -0 < +0). */
SPF int sp_order(sp_u32 w)
{
	return (w & SP_SIGN) != 0u ? (int)(~(w & 0x7FFFFFFFu)) : (int)w;
}
SPF sp_u32 sp_max(sp_u32 a, sp_u32 b) { return sp_order(a) < sp_order(b) ? b : a; }
SPF sp_u32 sp_min(sp_u32 a, sp_u32 b) { return sp_order(a) < sp_order(b) ? a : b; }

/* ITOF0: truncation to 24 significant bits. */
SPF sp_u32 sp_itof0(sp_u32 w)
{
	if (w == 0u) return 0u;
	const sp_u32 sign = w & SP_SIGN;
	const sp_u32 mag = sign != 0u ? 0u - w : w;
	const sp_u32 top = 31u - SP_CLZ(mag);
	const sp_u32 frac = top > 23u ? (mag >> (top - 23u)) : (mag << (23u - top));
	return sign | ((127u + top) << 23) | (frac & 0x007FFFFFu);
}

/* FTOI0 / FTOI4 (k = 0 or 4): saturation by sign from exponent field + k >= 158, else the value
 * times 2^k truncated toward zero. */
SPF sp_u32 sp_ftoi(sp_u32 f, sp_u32 k)
{
	const sp_u32 e = ((f >> 23) & 0xFFu) + k;
	if (e >= 158u) return (f & SP_SIGN) != 0u ? 0x80000000u : 0x7FFFFFFFu;
	if (e < 127u) return 0u;
	const sp_u32 mant = 0x00800000u | (f & 0x007FFFFFu);
	const sp_u32 mag = e >= 150u ? (mant << (e - 150u)) : (mant >> (150u - e));
	return (f & SP_SIGN) != 0u ? 0u - mag : mag;
}

/* The guard-band judgement J(g, B): six bits, +x 1, -x 2, +y 4, -y 8, +z 16, -z 32. */
SPF sp_u32 sp_judge(sp_u32 gx, sp_u32 gy, sp_u32 gz, sp_u32 b)
{
	const int bound = (int)(((b >> 23) & 0xFFu) != 0u ? (b & 0x7FFFFFFFu) : 0x007FFFFFu);
	sp_u32 j = 0u;
	if ((int)gx > bound) j |= 1u;
	if ((int)(gx ^ SP_SIGN) > bound) j |= 2u;
	if ((int)gy > bound) j |= 4u;
	if ((int)(gy ^ SP_SIGN) > bound) j |= 8u;
	if ((int)gz > bound) j |= 16u;
	if ((int)(gz ^ SP_SIGN) > bound) j |= 32u;
	return j;
}

/* Section 2.4: the mode index of a record's flags. */
SPF sp_u32 sp_mode_of(sp_u32 flags)
{
	if ((flags & 8u) != 0u) return 4u;
	if ((flags & 2u) != 0u) return 6u;
	if ((flags & 1u) != 0u) return 5u;
	if ((flags & 16u) != 0u) return 1u;
	if ((flags & (4u | 1024u)) != 0u) return 7u;
	if ((flags & 32u) != 0u) return 2u;
	if ((flags & 64u) != 0u) return 0u;
	if ((flags & 256u) != 0u) return 3u;
	return 0u;
}

/* ---- memory ------------------------------------------------------------------------------- */

SPF sp_u32 sp_word(SP_ARGS, sp_u32 q, sp_u32 l) { return SP_LD((4u * q + l) & 0xFFFu); }
SPF void sp_put(SP_ARGS, sp_u32 q, sp_u32 a, sp_u32 b, sp_u32 c, sp_u32 d)
{
	const sp_u32 w = (4u * q) & 0xFFFu;
	SP_ST(w, a);
	SP_ST(w + 1u, b);
	SP_ST(w + 2u, c);
	SP_ST(w + 3u, d);
}

/* ---- per-vertex geometry (section 2.5 steps 1-6) ----------------------------------------- */

typedef struct {
	sp_u32 cw;       /* clip w */
	sp_u32 q;        /* Q = DIV(1, cw) */
	sp_u32 x, y, z;  /* screen values (floats) */
	sp_u32 judge;    /* J_i */
} SpGeo;

SPF sp_u32 sp_clip_lane(SP_ARGS, sp_u32 l, sp_u32 px, sp_u32 py, sp_u32 pz)
{
	const sp_u32 a = sp_add(sp_mul(SP_VF(10u, l), px), sp_mul(SP_VF(11u, l), py));
	return sp_add(sp_add(a, sp_mul(SP_VF(12u, l), pz)), sp_mul(SP_VF(13u, l), SP_ONE));
}

SPF sp_u32 sp_guard(SP_ARGS, sp_u32 mode, sp_u32 l, sp_u32 sc)
{
	const sp_u32 scaled = sp_mul(SP_VF(31u, l), sc);
	if (mode == 4u) return sp_sub(scaled, sp_mul(SP_VF(1u, l), SP_ONE));
	if (mode == 3u) return sp_add(sp_sub(scaled, sp_mul(sp_add(0u, SP_ONE), SP_ONE)), sp_mul(0u, SP_ONE));
	return sp_add(sp_sub(0u, SP_ONE), scaled);
}

/* vq: the vertex's first qword (its colour). */
SPF SpGeo sp_geometry(SP_ARGS, sp_u32 vq, sp_u32 mode)
{
	const sp_u32 px = sp_word(SP_PASS, vq + 3u, 0u), py = sp_word(SP_PASS, vq + 3u, 1u), pz = sp_word(SP_PASS, vq + 3u, 2u);
	SpGeo g;
	const sp_u32 cx = sp_clip_lane(SP_PASS, 0u, px, py, pz);
	const sp_u32 cy = sp_clip_lane(SP_PASS, 1u, px, py, pz);
	const sp_u32 cz = sp_clip_lane(SP_PASS, 2u, px, py, pz);
	g.cw = sp_clip_lane(SP_PASS, 3u, px, py, pz);
	g.q = sp_div(SP_ONE, g.cw);
	g.x = sp_mul(cx, g.q);
	g.y = sp_mul(cy, g.q);
	g.z = sp_mul(cz, g.q);
	const sp_u32 bound = (mode == 3u || mode == 7u) ? SP_ONE : SP_VF(1u, 3u);
	g.judge = sp_judge(sp_guard(SP_PASS, mode, 0u, g.x), sp_guard(SP_PASS, mode, 1u, g.y), sp_guard(SP_PASS, mode, 2u, g.z), bound);
	return g;
}

SPF sp_u32 sp_out_mask(sp_u32 mode) { return mode == 3u ? 31u : 63u; }

/* The state one vertex hands the next within a record (section 2.7). */
typedef struct {
	sp_u32 j1, j2;  /* J_{i-1}, J_{i-2} */
	sp_u32 w, qv;   /* mode 4: the remembered W and Qv */
	sp_u32 s, t;    /* mode 7: the previous vertex's S and T output words */
} SpCarry;

/* ---- mode 7's angle map for a vertex that is not clipped: S0 and T0 before the Q product ---- */

typedef struct {
	sp_u32 s0, t0;
} SpPair;

SPF SpPair sp_angle_map(SP_ARGS, sp_u32 vq, sp_u32 flags)
{
	const sp_u32 nx = sp_word(SP_PASS, vq + 2u, 0u), ny = sp_word(SP_PASS, vq + 2u, 1u), nz = sp_word(SP_PASS, vq + 2u, 2u);
	const sp_u32 nw = sp_word(SP_PASS, vq + 2u, 3u);
	const sp_u32 dx = sp_sub(SP_VF(21u, 0u), sp_word(SP_PASS, vq + 3u, 0u));
	const sp_u32 dy = sp_sub(SP_VF(21u, 1u), sp_word(SP_PASS, vq + 3u, 1u));
	const sp_u32 dz = sp_sub(SP_VF(21u, 2u), sp_word(SP_PASS, vq + 3u, 2u));
	const sp_u32 rl = sp_erleng(dx, dy, dz);
	const sp_u32 ex = sp_mul(dx, rl), ey = sp_mul(dy, rl), ez = sp_mul(dz, rl);
	const sp_u32 yp = sp_mul(ny, ey), zp = sp_mul(nz, ez);
	const sp_u32 vx = SP_VF(1u, 0u), vy = SP_VF(1u, 1u), vz = SP_VF(1u, 2u);
	const sp_u32 ne = sp_add(sp_add(sp_mul(nx, ex), sp_mul(vx, yp)), sp_mul(vx, zp));
	const sp_u32 rx = sp_sub(sp_mul(sp_add(nx, nx), ne), sp_mul(vx, ex));
	const sp_u32 ry = sp_sub(sp_mul(sp_add(ny, ny), ne), sp_mul(vy, ey));
	const sp_u32 rz = sp_sub(sp_mul(sp_add(nz, nz), ne), sp_mul(vz, ez));
	const sp_u32 ax = rx & 0x7FFFFFFFu, ay = ry & 0x7FFFFFFFu, az = rz & 0x7FFFFFFFu, aw = nw & 0x7FFFFFFFu;
	const sp_u32 k9y = SP_VF(9u, 1u), k9w = SP_VF(9u, 3u);
	const sp_u32 h = (sp_sub(ax, az) & SP_SIGN) == 0u ? sp_mul(sp_eatan(0x75u, ax, ay, az, aw, az), k9y) : rx;
	const sp_u32 sx = sp_add(0u, az), sy = sp_add(0u, ax);
	const sp_u32 p2 = sp_eatan(0x74u, sx, sy, az, aw, sx);
	sp_u32 u = sp_sub(0u, sp_sub(sp_mul(p2, k9y), sp_mul(vx, k9w)));
	if ((sp_sub(h, 0u) & SP_SIGN) != 0u) u = sp_sub(vx, u);
	if ((sp_sub(rz, 0u) & SP_SIGN) != 0u) u = sp_sub(0u, u);
	SpPair r;
	r.s0 = sp_add(sp_mul(u, k9w), sp_mul(vx, k9w));
	r.t0 = sp_sub(0u, sp_add(sp_mul(ry, k9w), sp_mul(vy, k9w)));
	if ((r.s0 & SP_SIGN) != 0u || (flags & 1024u) == 0u) r.s0 = sp_add(r.s0, SP_ONE);
	return r;
}

/* ---- one vertex's three output qwords (sections 2.5 steps 7-9 and 2.6) ------------------- */

SPF SpCarry sp_emit(SP_ARGS, sp_u32 R, sp_u32 O, sp_u32 i, sp_u32 mode, sp_u32 flags, SpGeo g, SpCarry c)
{
	const sp_u32 vq = R + 6u + 4u * i, oq = O + 5u + 3u * i;
	const sp_u32 out = ((g.judge | c.j1 | c.j2) & sp_out_mask(mode)) != 0u ? 0xFFFFu : 0u;
	const sp_u32 adc = out & SP_REG_VI13 & 0xFFFFu;
	const sp_u32 clipped = adc != 0u ? 1u : 0u;
	const sp_u32 q = g.q;

	/* XYZF */
	const sp_u32 xw = sp_ftoi(g.x, 4u), yw = sp_ftoi(g.y, 4u);
	sp_u32 zw = 0u, fw;
	if (mode == 3u) {
		fw = out;
	} else {
		zw = sp_ftoi(g.z, 4u);
		const sp_u32 fog = sp_max(sp_min(sp_add(sp_add(SP_VF(6u, 3u), 0u), sp_mul(SP_VF(5u, 3u), g.cw)), SP_VF(9u, 2u)), 0u);
		fw = (adc | sp_ftoi(fog, 4u)) & 0xFFFFu;
	}

	const sp_u32 r = sp_word(SP_PASS, vq, 0u), gr = sp_word(SP_PASS, vq, 1u), b = sp_word(SP_PASS, vq, 2u), a = sp_word(SP_PASS, vq, 3u);
	const sp_u32 k1x = SP_VF(1u, 0u), k1y = SP_VF(1u, 1u), k1z = SP_VF(1u, 2u), k1w = SP_VF(1u, 3u);
	const sp_u32 k8w = SP_VF(8u, 3u), k9z = SP_VF(9u, 2u), k9w = SP_VF(9u, 3u);
	const sp_u32 qv = sp_mul(k1z, q);
	sp_u32 cr = r, cg = gr, cb = b, ca = a;  /* RGBAQ */
	sp_u32 s, t, sq = qv, s3;                /* ST */

	if (mode == 4u || mode == 7u) {
		s3 = sp_word(SP_PASS, R + 5u, 3u);
		if (mode == 4u) {
			ca = sp_ftoi(sp_mul(sp_itof0(a), k8w), 0u);
			const sp_u32 nx = sp_word(SP_PASS, vq + 2u, 0u), ny = sp_word(SP_PASS, vq + 2u, 1u), nz = sp_word(SP_PASS, vq + 2u, 2u);
			const sp_u32 dx = sp_sub(SP_VF(21u, 0u), sp_word(SP_PASS, vq + 3u, 0u));
			const sp_u32 dy = sp_mul(sp_sub(SP_VF(21u, 1u), sp_word(SP_PASS, vq + 3u, 1u)), SP_VF(31u, 3u));
			const sp_u32 dz = sp_sub(SP_VF(21u, 2u), sp_word(SP_PASS, vq + 3u, 2u));
			const sp_u32 rl = sp_erleng(dx, dy, dz);
			const sp_u32 cs = sp_add(0u, SP_VF(3u, 3u)), sn = sp_add(0u, SP_VF(2u, 3u)), ns = sp_sub(0u, SP_VF(2u, 3u));
			const sp_u32 tx = sp_add(sp_mul(cs, dx), sp_mul(sn, dz));
			const sp_u32 tz = sp_add(sp_mul(ns, dx), sp_mul(cs, dz));
			const sp_u32 ex = sp_mul(tx, rl), ey = sp_mul(dy, rl), ez = sp_mul(tz, rl);
			const sp_u32 yp = sp_mul(ey, ny), zp = sp_mul(ez, nz);
			if (clipped == 0u) {
				const sp_u32 ne = sp_add(sp_add(sp_mul(ex, nx), sp_mul(k1x, yp)), sp_mul(k1x, zp));
				const sp_u32 rx = sp_add(sp_add(sp_sub(0u, ex), sp_mul(sp_add(nx, nx), ne)), sp_mul(k1x, SP_ONE));
				const sp_u32 rz = sp_add(sp_add(sp_sub(0u, ez), sp_mul(sp_add(nz, nz), ne)), sp_mul(k1z, SP_ONE));
				c.w = sp_mul(k9w, q);
				c.qv = qv;
				s = sp_mul(rx, c.w);
				t = sp_mul(sp_mul(k1y, rz), c.w);
			} else {
				s = sp_mul(rl, c.w);
				t = sp_mul(yp, c.w);
				sq = c.qv;
			}
		} else {
			const sp_u32 ki = SP_REG_I;
			cr = sp_ftoi(sp_mul(k1x, ki), 0u);
			cg = sp_ftoi(sp_mul(k1y, ki), 0u);
			cb = sp_ftoi(sp_mul(k1z, ki), 0u);
			ca = sp_ftoi(sp_mul(k1w, ki), 0u);
			sp_u32 s0 = c.s, t0 = c.t;
			if (clipped == 0u) {
				const SpPair p = sp_angle_map(SP_PASS, vq, flags);
				s0 = p.s0;
				t0 = p.t0;
			}
			s = sp_mul(s0, q);
			t = sp_mul(t0, q);
			c.s = s;
			c.t = t;
		}
	} else {
		const sp_u32 ts = sp_word(SP_PASS, vq + 1u, 0u), tt = sp_word(SP_PASS, vq + 1u, 1u);
		s3 = sp_word(SP_PASS, vq + 1u, 3u);
		if (mode == 5u || mode == 6u) {
			const sp_u32 ki = SP_REG_I;
			cr = sp_ftoi(sp_mul(k1x, ki), 0u);
			cg = sp_ftoi(sp_mul(k1y, ki), 0u);
			cb = sp_ftoi(sp_mul(k1z, ki), 0u);
			ca = sp_ftoi(sp_mul(sp_mul(k1w, ki), k8w), 0u);
			const sp_u32 nx = sp_word(SP_PASS, vq + 2u, 0u), ny = sp_word(SP_PASS, vq + 2u, 1u), nz = sp_word(SP_PASS, vq + 2u, 2u);
			const sp_u32 k9x = SP_VF(9u, 0u);
			const sp_u32 ex = sp_mul(sp_add(sp_add(sp_mul(SP_VF(28u, 0u), nx), sp_mul(SP_VF(29u, 0u), ny)), sp_mul(SP_VF(30u, 0u), nz)), k9x);
			const sp_u32 ey = sp_mul(sp_add(sp_add(sp_mul(SP_VF(28u, 1u), nx), sp_mul(SP_VF(29u, 1u), ny)), sp_mul(SP_VF(30u, 1u), nz)), k9x);
			s = sp_mul(sp_add(ex, mode == 5u ? k9w : ts), q);
			t = sp_mul(sp_add(ey, mode == 5u ? k9w : tt), q);
		} else {
			s = sp_mul(ts, q);
			t = sp_mul(tt, q);
			if (mode == 0u) {
				const sp_u32 nx = sp_word(SP_PASS, vq + 2u, 0u), ny = sp_word(SP_PASS, vq + 2u, 1u), nz = sp_word(SP_PASS, vq + 2u, 2u);
				sp_u32 d[3];
				for (sp_u32 l = 0u; l < 3u; ++l)
					d[l] = sp_max(sp_add(sp_add(sp_mul(SP_VF(2u, l), nx), sp_mul(SP_VF(3u, l), ny)), sp_mul(SP_VF(4u, l), nz)), 0u);
				sp_u32 lit[3];
				for (sp_u32 l = 0u; l < 3u; ++l) {
					const sp_u32 light = sp_add(sp_add(sp_mul(SP_VF(5u, l), d[0]), sp_mul(SP_VF(6u, l), d[1])), sp_mul(SP_VF(7u, l), d[2]));
					const sp_u32 vc = sp_itof0(sp_word(SP_PASS, vq, l));
					lit[l] = sp_ftoi(sp_min(sp_add(sp_mul(light, vc), sp_mul(SP_VF(1u, l), SP_VF(8u, l))), k9z), 0u);
				}
				cr = lit[0];
				cg = lit[1];
				cb = lit[2];
				ca = sp_ftoi(sp_add(sp_mul(sp_mul(SP_ONE, k8w), sp_itof0(a)), sp_mul(0u, k8w)), 0u);
			} else if (mode == 2u) {
				cr = sp_ftoi(sp_min(sp_add(sp_itof0(r), SP_VF(8u, 0u)), k9z), 0u);
				cg = sp_ftoi(sp_min(sp_add(sp_itof0(gr), SP_VF(8u, 1u)), k9z), 0u);
				cb = sp_ftoi(sp_min(sp_add(sp_itof0(b), SP_VF(8u, 2u)), k9z), 0u);
				ca = sp_ftoi(sp_itof0(a), 0u);
			}
			/* modes 1 and 3: the colour qword, raw */
		}
	}

	sp_put(SP_PASS, oq, s, t, sq, s3);
	sp_put(SP_PASS, oq + 1u, cr, cg, cb, ca);
	sp_put(SP_PASS, oq + 2u, xw, yw, zw, fw);
	c.j2 = c.j1;
	c.j1 = g.judge;
	return c;
}

/* ---- a record ------------------------------------------------------------------------------ */

SPF sp_u32 sp_judge_at(SP_ARGS, sp_u32 R, int j, sp_u32 mode, sp_u32 jpre)
{
	if (j < 0) return jpre;
	return sp_geometry(SP_PASS, R + 6u + 4u * (sp_u32)j, mode).judge;
}

/* One record: header at qword R of the image, output from qword O; k: all vertices (SP_ALL) or
 * vertex k only (its three qwords; for k 0 also the header copy), with the full sequential
 * result (section 2.7, second option: the state vertex k inherits is rebuilt from the vertices
 * before it). Returns 1 when another record follows, 0 at the start's end (2: SP_ONLY_MODE
 * differs from the record's mode). */
SPF sp_u32 sp_stage_record(SP_ARGS, sp_u32 R, sp_u32 O, sp_u32 k)
{
	const sp_u32 flags = sp_word(SP_PASS, R, 0u) & 0xFFFFu;
	sp_u32 mode = sp_mode_of(flags);
#ifdef SP_ONLY_MODE
	if (mode != (sp_u32)(SP_ONLY_MODE)) return 2u;
	mode = (sp_u32)(SP_ONLY_MODE);
#endif
	const sp_u32 tag = sp_word(SP_PASS, R + 5u, 0u);
	const sp_u32 n = tag & SP_REG_VI12 & 0xFFFFu;
	if (k == SP_ALL || k == 0u)
		for (sp_u32 h = 0u; h < 5u; ++h)
			sp_put(SP_PASS, O + h, sp_word(SP_PASS, R + 1u + h, 0u), sp_word(SP_PASS, R + 1u + h, 1u),
			       sp_word(SP_PASS, R + 1u + h, 2u), sp_word(SP_PASS, R + 1u + h, 3u));
	const sp_u32 more = n == 0u ? 0u : ((tag & 0x8000u) == 0u ? 1u : 0u);
	if (n == 0u || (k != SP_ALL && k >= n)) return more;

	const sp_u32 jpre = sp_judge(SP_VF(31u, 0u), SP_VF(31u, 1u), SP_VF(31u, 2u), SP_ONE);
	SpCarry c;
	c.j1 = jpre;
	c.j2 = jpre;
	c.w = sp_word(SP_PASS, R + 3u, 3u);
	c.qv = sp_word(SP_PASS, R + 5u, 2u);
	c.s = tag;
	c.t = sp_word(SP_PASS, R + 5u, 1u);

	if (k == SP_ALL) {
		for (sp_u32 i = 0u; i < n; ++i) c = sp_emit(SP_PASS, R, O, i, mode, flags, sp_geometry(SP_PASS, R + 6u + 4u * i, mode), c);
		return more;
	}

	/* Vertex k alone: its judgement history, then (modes 4 and 7, a clipped vertex) the values
	 * carried from the most recent vertex that was not clipped. */
	const int kk = (int)k;
	const SpGeo gk = sp_geometry(SP_PASS, R + 6u + 4u * k, mode);
	c.j1 = sp_judge_at(SP_PASS, R, kk - 1, mode, jpre);
	c.j2 = sp_judge_at(SP_PASS, R, kk - 2, mode, jpre);
	if ((mode == 4u || mode == 7u) && (SP_REG_VI13 & 0xFFFFu) != 0u && ((gk.judge | c.j1 | c.j2) & 63u) != 0u) {
		int found = -1;
		sp_u32 ja = c.j1, jb = c.j2;
		for (int j = kk - 1; j >= 0; --j) {
			const sp_u32 jc = sp_judge_at(SP_PASS, R, j - 2, mode, jpre);
			if (((ja | jb | jc) & 63u) == 0u) {
				found = j;
				break;
			}
			ja = jb;
			jb = jc;
		}
		if (found >= 0) {
			const sp_u32 fq = R + 6u + 4u * (sp_u32)found;
			const SpGeo gf = sp_geometry(SP_PASS, fq, mode);
			if (mode == 4u) {
				c.w = sp_mul(SP_VF(9u, 3u), gf.q);
				c.qv = sp_mul(SP_VF(1u, 2u), gf.q);
			} else {
				const SpPair p = sp_angle_map(SP_PASS, fq, flags);
				c.s = sp_mul(p.s0, gf.q);
				c.t = sp_mul(p.t0, gf.q);
			}
		}
		if (mode == 7u)
			for (int m = found + 1; m < kk; ++m) {
				const sp_u32 qm = sp_geometry(SP_PASS, R + 6u + 4u * (sp_u32)m, mode).q;
				c.s = sp_mul(c.s, qm);
				c.t = sp_mul(c.t, qm);
			}
	}
	sp_emit(SP_PASS, R, O, k, mode, flags, gk, c);
	return more;
}
