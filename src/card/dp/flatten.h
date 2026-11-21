/* flatten.h: the program format of the density program (front "flatten") and its interpreter.
 *
 * The game compiles a density function into a tree of DensitySampler objects. The flattener
 * (mod/.../dp/flatten/Flattener.java) turns that tree into one block: the card checks it with
 * dp_program_check and runs it with dp_run over a volume (struct dp_vol, mcdensity.h). Little
 * endian, every record 64 bytes, every offset a multiple of 64 and checked before it is followed.
 *
 *   block = head (64 B) | node records (64 B each) | domain records (64 B each) | params area
 *
 * NODES. A node names its opcode, its input nodes (indices of earlier nodes: an input always
 * precedes its user, so program order is evaluation order and no cycle can exist) and the byte
 * offset of its params in the params area. Every node is a distinct (sampler object, domain)
 * pair: a sampler reached through two parents is one node, a sampler reached in two domains is
 * two nodes (the game evaluates it twice, once per volume).
 *
 * DOMAINS. The game does not evaluate a whole tree on one volume. A SliceFunction evaluates its
 * input on a volume with one lattice point along the sliced axes (the 16 x 384 x 16 chunk volume
 * of the overworld becomes 16 x 1 x 16), and an InterpolatedFunction evaluates its input on the
 * lattice of cell corners (5 x 49 x 5) and interpolates. A domain is such a volume, derived from
 * its parent domain and the request volume by pure integer arithmetic (dp_vol_derive below, which
 * copies the game's formulas). Domain 0 is the request volume. A node's register lives in the
 * node's domain: its length is that domain's npad. A node of a deriving op (slice, interpolated)
 * has dom = the parent domain and in_dom = the derived one, its kernel receives the volume of
 * dom and derives the input's volume with dp_vol_derive.
 *
 * VALID FOR THE EMPTY CONTEXT. The program is the tree as the game evaluates it with no
 * structures and no blender in the SamplerContext. A node that reads the context is either
 * DP_OP_HOST (ContextBoundSampler: the host fills its register) or flagged DP_NF_CONTEXT
 * (BlendDensity: identity for an empty context). A request that carries a context must send
 * those registers itself. See docs/fronts/flatten.md.
 *
 * Integer code only in flatten.c; the kernels do the float math (mcdensity.h). */
#ifndef FLATTEN_H
#define FLATTEN_H
#include <stdint.h>
#include "mcdensity.h"

#define DP_MAGIC 0x50444850u /* "PHDP" */
#define DP_VERSION 1u
#define DP_MAX_NODES 1024u
#define DP_MAX_DOMS 64u
#define DP_MAX_IN 8u
#define DP_MAX_FLOATS (1u << 26) /* largest volume a register may span */

struct dp_head {
    uint32_t magic, version;
    uint32_t nnodes, ndoms;
    uint32_t nodes_off, doms_off, params_off; /* byte offsets from the block start, multiples of 64 */
    uint32_t params_bytes;                    /* length of the params area */
    uint32_t total_bytes;                     /* the whole block, a multiple of 64 */
    uint32_t root;                            /* node whose register is the answer */
    uint32_t nhost;                           /* host registers the request must supply, slots 0..nhost-1 */
    uint32_t nnoise;                          /* noise slots named by params (the noise front's tables) */
    uint32_t flags, pad[3];
};

/* node flags */
#define DP_NF_CONTEXT 1u /* reads the SamplerContext; the program assumes it is empty */
#define DP_NF_ALIAS 2u   /* output register is input 0's register: no kernel, no copy */

struct dp_node {
    uint32_t op;         /* DP_OP_* */
    uint32_t dom;        /* domain of the output register */
    uint32_t in_dom;     /* domain of every input register */
    uint32_t nin;        /* inputs used in in[] */
    uint32_t params_off; /* from the params area, a multiple of 64; 0 with params_len 0 when none */
    uint32_t params_len;
    uint32_t flags;
    uint32_t in[DP_MAX_IN];
    uint32_t pad;
};

/* domain kinds: how a domain's volume derives from its parent's */
#define DP_DOM_ROOT 0u     /* the request volume (domain 0 only) */
#define DP_DOM_SLICE_X 1u  /* a = block x: one point along x */
#define DP_DOM_SLICE_Y 2u  /* b = block y */
#define DP_DOM_SLICE_Z 3u  /* c = block z */
#define DP_DOM_SLICE_XZ 4u /* a = block x, c = block z */
#define DP_DOM_INTERP 5u   /* a = cell size in x and z, b = cell size in y: the lattice of cell corners */
#define DP_DOM_KINDS 6u

struct dp_dom {
    uint32_t parent; /* an earlier domain; 0 for the root */
    uint32_t kind;
    int32_t a, b, c;
    uint32_t pad[11];
};

/* opcodes: stable numbers, one per sampler class of the game (flatten-census.txt lists which occur) */
enum dp_op {
    DP_OP_HOST = 0,         /* a node the card cannot evaluate: host_regs[slot] */
    DP_OP_CACHE = 1,        /* CachingDensitySampler: alias of the input (id in params) */
    DP_OP_CONSTANT = 2,     /* ConstantFunction$Sampler */
    DP_OP_NOISE = 3,        /* NoiseFunction$Sampler */
    DP_OP_NOISE_SHIFTED_XZ = 4,  /* NoiseFunction$ShiftedXzSampler: in = shiftX, shiftZ */
    DP_OP_NOISE_SHIFTED_XYZ = 5, /* NoiseFunction$ShiftedXyzSampler: in = shiftX, shiftY, shiftZ */
    DP_OP_SHIFT_B = 6,      /* ShiftNoiseFunction$ShiftB$1 (anonymous): noise 0.25, 0.25, amplitude 4.0 */
    DP_OP_END_ISLAND = 7,   /* EndIslandFunction$Sampler */
    DP_OP_DISTANCE_TO_POINT = 8, /* DistanceToPointFunction$Sampler */
    DP_OP_GRADIENT_CLAMPED = 9,  /* GradientFunction$ClampedSampler */
    DP_OP_GRADIENT_REPEAT = 10,  /* GradientFunction$RepeatSampler */
    DP_OP_GRADIENT_MIRRORED = 11, /* GradientFunction$MirroredRepeatSampler */
    DP_OP_ADD = 16,         /* BinaryFunction$AddSampler: left + right */
    DP_OP_SUB = 17,         /* left - right */
    DP_OP_MUL = 18,         /* left * right */
    DP_OP_DIV = 19,         /* left / right */
    DP_OP_MIN = 20,         /* Math.min(left, right); params: the game's rightMinValue */
    DP_OP_MAX = 21,         /* Math.max(left, right); params: the game's rightMaxValue */
    DP_OP_CONST_ADD = 22,   /* x + c */
    DP_OP_CONST_SUB = 23,   /* c - x */
    DP_OP_CONST_MUL = 24,   /* x * c */
    DP_OP_CONST_DIV = 25,   /* c / x */
    DP_OP_CONST_MIN = 26,   /* Math.min(x, c) */
    DP_OP_CONST_MAX = 27,   /* Math.max(x, c) */
    DP_OP_ABS = 32,
    DP_OP_SQUARE = 33,
    DP_OP_CUBE = 34,
    DP_OP_SQRT = 35,
    DP_OP_NEGATE = 36,
    DP_OP_RECIPROCAL = 37,
    DP_OP_SQUEEZE = 38,
    DP_OP_LOG = 39,
    DP_OP_SIGN = 40,
    DP_OP_LEAKY_RELU = 41,  /* params: negativeFactor */
    DP_OP_CLAMP = 48,       /* params: min, max */
    DP_OP_LERP = 49,        /* in = alpha, first, second */
    DP_OP_LERP_CONST_FIRST = 50,  /* in = alpha, second; params: first */
    DP_OP_LERP_CONST_SECOND = 51, /* in = alpha, first; params: second */
    DP_OP_POW = 52,         /* in = base, exponent */
    DP_OP_POW_CONST_BASE = 53, /* in = exponent; params: base (double) */
    DP_OP_POW_CONST_EXP = 54,  /* in = base; params: exponent (double) */
    DP_OP_RANGE_CHOICE = 55,   /* in = input, whenInRange, whenOutOfRange; params: min inclusive, max exclusive */
    DP_OP_RANGE_CHOICE_CONST = 56, /* in = input; params: min, max, whenInRange, whenOutOfRange */
    DP_OP_ROUND = 57,       /* in = input, multiple; params: type (RoundFunction$Type ordinal) */
    DP_OP_ROUND_INT_MULTIPLE = 58, /* in = input; params: type */
    DP_OP_INTERVAL_SELECT = 59,    /* in = input, samplers[0..n]; params: n thresholds */
    DP_OP_INTERVAL_SINGLE = 60,    /* in = input, ifBelow, ifAbove; params: threshold */
    DP_OP_SPLINE = 61,      /* SplineFunction$Sampler: in = coordinates by index; params: the block of spline.h */
    DP_OP_INTERPOLATED = 62, /* in = input (domain: cell corners); out in the parent domain */
    DP_OP_SLICE_X = 63,     /* in = input (domain: one x), broadcast along x */
    DP_OP_SLICE_Y = 64,
    DP_OP_SLICE_Z = 65,
    DP_OP_SLICE_XZ = 66,
    DP_OP_BLEND_DENSITY = 67, /* BlendDensityFunction$Sampler: alias of the input for an empty context */
    DP_OP_CONTEXT = 68,     /* ContextBoundSampler folded to its fallback (flatten option): alias of the input, valid for an empty context */
    DP_OP_COUNT = 69
};

/* host reasons, in dp_p_host */
#define DP_HOST_CONTEXT 1u  /* ContextBoundSampler */
#define DP_HOST_UNKNOWN 2u  /* a class with no opcode, or an object the flattener could not read */
#define DP_HOST_POINTWISE 3u /* FindTopSurface: samples its density point by point at data dependent y */
#define DP_HOST_ARITY 4u    /* more inputs than DP_MAX_IN */
#define DP_HOST_NOKERNEL 5u /* a class that has an opcode and no card kernel: Log, Pow (Math.log, Math.pow), EndIsland */
#define DP_HOST_REFUSED 6u  /* the spline kernel's table rules refuse the spline (SplineFlattener.NotOffloadable) */

/* ---- params layouts (little endian, sizes fixed) ----
 * The params of a node are the params struct of the kernel that runs it: arith.h, interp.h, noise.h, spline.h are the
 * authority (docs/fronts/link.md has the table, src/card/dp/link.c asserts every offset below against those headers).
 * The structs here are the VIEWS flatten.c needs for its own structural checks and the layouts of the ops that no
 * other front owns (host, cache); a field is read only at the offset the kernel's struct gives it. */
struct dp_p_f1 { float c; uint32_t pad[3]; };               /* CONSTANT value; CONST_* c; LEAKY negativeFactor; INTERVAL_SINGLE threshold; MIN/MAX bound; LERP_CONST_* the constant */
struct dp_p_f2 { float a, b; uint32_t pad[2]; };            /* CLAMP min, max */
struct dp_p_range { float min_incl, max_excl, when_in, when_out; }; /* RANGE_CHOICE (when_* zero), RANGE_CHOICE_CONST */
struct dp_p_i1 { int32_t a; uint32_t pad[3]; };             /* CACHE id; ROUND type */
struct dp_p_noise { uint32_t magic, version, nlayers, layers_off; }; /* head of a NoiseBlock (noise.h dp_noise_params): NOISE, SHIFTED_*, SHIFT_B; the whole block is the node's params */
struct dp_p_dist { int32_t x, y, z, metric; };              /* DISTANCE_TO_POINT = dp_interp_distance; metric: DistanceMetric ordinal */
struct dp_p_grad { int32_t mode, axis, from, a, b; float from_value, factor; int32_t pad; }; /* = dp_interp_gradient: mode 0 clamped 1 repeat 2 mirrored; axis 0 x 1 y 2 z; clamped a = min, b = max; else a = range */
struct dp_p_interval { uint32_t nthr, nsamp, thr_off, reserved; }; /* = dp_arith_intervalselect: nthr thresholds as float32 at thr_off, nsamp = nthr + 1 samplers, nin = nsamp + 1 */
struct dp_p_slice { int32_t mode, x, y, z; };               /* = dp_interp_slice (mode 0 x, 1 y, 2 z, 3 xz) with the fixed block coordinates in the kernel's pad (only the sliced ones are meaningful) */
struct dp_p_interp { int32_t cell_xz, cell_y; float inv_xz, inv_y; }; /* the first 16 bytes of dp_interp_cell; the corner volume that follows it there is made by link.c's adapter */
struct dp_p_host { uint32_t reason, slot, name_len, pad; }; /* followed by name_len bytes of the sampler's class name */
struct dp_p_spline { uint32_t magic, version, len, ncoord; }; /* head of a spline block (spline.h dp_spline_head): the node's params are the whole block; ncoord = nin */
_Static_assert(sizeof(struct dp_head) == 64, "head is one line");
_Static_assert(sizeof(struct dp_node) == 64, "a node is one line");
_Static_assert(sizeof(struct dp_dom) == 64, "a domain is one line");
_Static_assert(sizeof(struct dp_p_grad) == 32 && sizeof(struct dp_p_interval) == 16 && sizeof(struct dp_p_slice) == 16, "params sizes");

/* ---- API ---- */
#define DP_OK 0
#define DP_E_CHECK (-1)  /* the block failed dp_program_check */
#define DP_E_VOL (-2)    /* the request volume is not usable */
#define DP_E_ARENA (-3)  /* the arena is too small; stats->arena_floats_hw says how many floats a run needs */
#define DP_E_KERNEL (-4) /* an opcode of the program has no kernel */
#define DP_E_HOST (-5)   /* a host register is missing */
#define DP_E_ARG (-6)

/* 0 when every index and offset of the block stays inside len bytes and the structure is valid
 * (see flatten.c), else -1. Every record, offset, count, input order, domain relation and params
 * layout is proven before any is followed. */
int dp_program_check(const void *blk, uint64_t len);
/* The same, and every node's own params checked by the check of its opcode when checks[op] is not NULL. */
int dp_program_check_kernels(const void *blk, uint64_t len, dp_check *const *checks);

/* Fills n and npad of a volume from its sizes; -1 when a size is not positive or the volume exceeds DP_MAX_FLOATS. */
int dp_vol_fill(struct dp_vol *v);
/* The volume of a derived domain from its parent's (the game's own formulas, copied); 0 or -1. */
int dp_vol_derive(uint32_t kind, int32_t a, int32_t b, int32_t c, const struct dp_vol *parent, struct dp_vol *out);

struct dp_run_stats {
    uint32_t nodes;      /* nodes in the program */
    uint32_t kernels;    /* kernel calls the program makes (counted by the plan, so a dry run reports them) */
    uint32_t aliases;    /* nodes that share their input's register */
    uint32_t hosts;      /* nodes whose register the host supplied */
    uint32_t inplace;    /* nodes whose output reuses a dying input's register */
    uint32_t peak_live;  /* most registers live at once (a register an alias shares counts once) */
    uint64_t peak_floats; /* most floats live at once, host registers included */
    uint64_t arena_floats_hw; /* floats of arena the run needs (high water of the allocator) */
};

#define DP_RUN_CHECK 1u    /* run dp_program_check first */
#define DP_RUN_NOINPLACE 2u /* never reuse an input's register for the output */

/* Runs a program: every node once, in order, then the root's register.
 *   vol         the request volume (sizes, origin, steps); n and npad are recomputed
 *   kernels     kernels[DP_OP_COUNT], indexed by opcode (NULL for ops the program does not use)
 *   arena       64-byte aligned floats for the registers, arena_floats long; NULL plans only: no kernel
 *               runs and stats->arena_floats_hw is set (a dry run with the same allocator)
 *   host_regs   host_regs[slot] for DP_OP_HOST nodes, each npad(domain) floats, 64-byte aligned
 *   *root_out   the root's register (inside the arena or a host register); valid until the arena is reused
 * Returns DP_OK or a DP_E_* code. */
int dp_run(const void *blk, uint64_t len, const struct dp_vol *vol, dp_kernel *const *kernels, float *arena, uint64_t arena_floats,
    float *const *host_regs, uint32_t nhost_regs, uint32_t flags, float **root_out, struct dp_run_stats *stats);
#endif
