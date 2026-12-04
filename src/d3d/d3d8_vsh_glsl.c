/**
 * NV2A vertex program -> GLSL ES (see d3d8_glsl.h). Statement for statement
 * d3d8_vsh_msl.c (itself the HLSL emitter's twin); the differences are GLSL's
 * alone: vec4 for float4, the component-wise compares through equal(),
 * lessThan() and mix() over a bvec (GLSL's == on vectors is one bool),
 * floatBitsToUint for as_type<uint>, uintBitsToFloat for INFINITY,
 * inversesqrt for rsqrt, abs for fabs, clamp for saturate, the inputs as
 * attributes rather than a buffer, and the clip epilogue (D5, D6).
 */
#include "d3d8_glsl.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char *buf;
    int   pos;
    int   size;
    int   overflow;
} StrBuf;

static void sb_init(StrBuf *sb, char *buf, int size)
{
    sb->buf = buf;
    sb->pos = 0;
    sb->size = size;
    sb->overflow = 0;
    if (size > 0)
        buf[0] = '\0';
}

static void sb_append(StrBuf *sb, const char *fmt, ...)
{
    va_list ap;
    int remaining, n;
    if (sb->overflow || sb->pos >= sb->size - 1) {
        sb->overflow = 1;
        return;
    }
    remaining = sb->size - sb->pos;
    va_start(ap, fmt);
    n = vsnprintf(sb->buf + sb->pos, (size_t)remaining, fmt, ap);
    va_end(ap);
    if (n >= 0 && n < remaining)
        sb->pos += n;
    else
        sb->overflow = 1;
}

static const char g_comp[] = "xyzw";

static void emit_swizzle(StrBuf *sb, const NV2AVshSwizzle *s)
{
    if (s->x == 0 && s->y == 1 && s->z == 2 && s->w == 3)
        return;
    sb_append(sb, ".%c%c%c%c", g_comp[s->x & 3], g_comp[s->y & 3],
              g_comp[s->z & 3], g_comp[s->w & 3]);
}

static void emit_source(StrBuf *sb, const NV2AVshSrcOperand *src, int scalar)
{
    if (src->negate)
        sb_append(sb, "(-");
    switch (src->reg_type) {
    case NV2A_VSH_REG_TEMP:
        if (src->reg_index <= 12)
            sb_append(sb, "R%d", src->reg_index);   /* R12 is oPos */
        else
            sb_append(sb, "vec4(0.0)");
        break;
    case NV2A_VSH_REG_INPUT:
        sb_append(sb, "v%d", src->reg_index);
        break;
    case NV2A_VSH_REG_CONST:
        if (src->rel_addr)
            sb_append(sb, "c[clamp(a0 + %d, 0, %d)]", src->reg_index,
                      NV2A_VS_MAX_CONSTANTS - 1);
        else
            sb_append(sb, "c[%d]", src->reg_index);
        break;
    default:
        sb_append(sb, "vec4(0.0)");
        break;
    }
    if (scalar)
        sb_append(sb, ".%c", g_comp[src->swizzle.x & 3]);
    else
        emit_swizzle(sb, &src->swizzle);
    if (src->negate)
        sb_append(sb, ")");
}

static void emit_write_mask(StrBuf *sb, uint8_t mask)
{
    if (mask == 0xF)
        return;
    sb_append(sb, ".");
    if (mask & 0x8) sb_append(sb, "x");
    if (mask & 0x4) sb_append(sb, "y");
    if (mask & 0x2) sb_append(sb, "z");
    if (mask & 0x1) sb_append(sb, "w");
}

static const char *output_reg_name(NV2AVshOutputReg reg)
{
    switch (reg) {
    case NV2A_VSH_OUT_POS: return "oPos";
    case NV2A_VSH_OUT_D0:  return "oD0";
    case NV2A_VSH_OUT_D1:  return "oD1";
    case NV2A_VSH_OUT_FOG: return "oFog";
    case NV2A_VSH_OUT_PTS: return "oPts";
    case NV2A_VSH_OUT_B0:  return "oB0";
    case NV2A_VSH_OUT_B1:  return "oB1";
    case NV2A_VSH_OUT_T0:  return "oT0";
    case NV2A_VSH_OUT_T1:  return "oT1";
    case NV2A_VSH_OUT_T2:  return "oT2";
    case NV2A_VSH_OUT_T3:  return "oT3";
    default:               return NULL;
    }
}

static void emit_dest_assign(StrBuf *sb, const NV2AVshDstOperand *dst, const char *val)
{
    if (dst->temp_reg >= 0 && dst->write_mask != 0) {
        sb_append(sb, "        R%d", dst->temp_reg);
        emit_write_mask(sb, dst->write_mask);
        sb_append(sb, " = %s", val);
        emit_write_mask(sb, dst->write_mask);
        sb_append(sb, ";\n");
    }
    if (dst->output_reg != NV2A_VSH_OUT_NONE && dst->out_mask != 0) {
        const char *name = output_reg_name(dst->output_reg);
        if (name) {
            sb_append(sb, "        %s", name);
            emit_write_mask(sb, dst->out_mask);
            sb_append(sb, " = %s", val);
            emit_write_mask(sb, dst->out_mask);
            sb_append(sb, ";\n");
        }
    }
}

static int emit_mac_op(StrBuf *sb, const NV2AVshInstruction *inst)
{
    const NV2AVshSrcOperand *A = &inst->mac_src[0];
    const NV2AVshSrcOperand *B = &inst->mac_src[1];
    const NV2AVshSrcOperand *C = &inst->mac_src[2];

    if (inst->mac_op == NV2A_VSH_MAC_NOP)
        return 0;
    if (inst->mac_op == NV2A_VSH_MAC_ARL) {
        sb_append(sb, "        int a0n = int(floor(");
        emit_source(sb, A, 1);
        sb_append(sb, " + 0.001));\n");
        return 0;
    }
    sb_append(sb, "        vec4 mac = ");
    switch (inst->mac_op) {
    case NV2A_VSH_MAC_MOV:
        emit_source(sb, A, 0);
        break;
    case NV2A_VSH_MAC_MUL:
        sb_append(sb, "nv_mul("); emit_source(sb, A, 0); sb_append(sb, ", ");
        emit_source(sb, B, 0); sb_append(sb, ")");
        break;
    case NV2A_VSH_MAC_ADD:
        emit_source(sb, A, 0); sb_append(sb, " + "); emit_source(sb, C, 0);
        break;
    case NV2A_VSH_MAC_MAD:
        /* One expression, as the MSL and the HLSL: a GLSL ES compiler may
         * fuse a * b + c (no precise before ES 3.2); the residue goes into
         * the gles golden tolerance (D11). */
        sb_append(sb, "nv_mad("); emit_source(sb, A, 0); sb_append(sb, ", ");
        emit_source(sb, B, 0); sb_append(sb, ", "); emit_source(sb, C, 0);
        sb_append(sb, ")");
        break;
    case NV2A_VSH_MAC_DP3:
        sb_append(sb, "vec4(dot(("); emit_source(sb, A, 0);
        sb_append(sb, ").xyz, ("); emit_source(sb, B, 0);
        sb_append(sb, ").xyz))");
        break;
    case NV2A_VSH_MAC_DPH:
        sb_append(sb, "vec4(dot(("); emit_source(sb, A, 0);
        sb_append(sb, ").xyz, ("); emit_source(sb, B, 0);
        sb_append(sb, ").xyz) + ("); emit_source(sb, B, 0);
        sb_append(sb, ").w)");
        break;
    case NV2A_VSH_MAC_DP4:
        sb_append(sb, "vec4(dot("); emit_source(sb, A, 0);
        sb_append(sb, ", "); emit_source(sb, B, 0);
        sb_append(sb, "))");
        break;
    case NV2A_VSH_MAC_DST:
        sb_append(sb, "vec4(1.0, ("); emit_source(sb, A, 0);
        sb_append(sb, ").y * ("); emit_source(sb, B, 0);
        sb_append(sb, ").y, ("); emit_source(sb, A, 0);
        sb_append(sb, ").z, ("); emit_source(sb, B, 0);
        sb_append(sb, ").w)");
        break;
    case NV2A_VSH_MAC_MIN:
        sb_append(sb, "min("); emit_source(sb, A, 0);
        sb_append(sb, ", "); emit_source(sb, B, 0); sb_append(sb, ")");
        break;
    case NV2A_VSH_MAC_MAX:
        sb_append(sb, "max("); emit_source(sb, A, 0);
        sb_append(sb, ", "); emit_source(sb, B, 0); sb_append(sb, ")");
        break;
    case NV2A_VSH_MAC_SLT:
        sb_append(sb, "vec4(lessThan(("); emit_source(sb, A, 0);
        sb_append(sb, "), ("); emit_source(sb, B, 0); sb_append(sb, ")))");
        break;
    case NV2A_VSH_MAC_SGE:
        sb_append(sb, "vec4(greaterThanEqual(("); emit_source(sb, A, 0);
        sb_append(sb, "), ("); emit_source(sb, B, 0); sb_append(sb, ")))");
        break;
    default:
        sb_append(sb, "vec4(0.0)");
        break;
    }
    sb_append(sb, ";\n");
    return 1;
}

static int emit_ilu_op(StrBuf *sb, const NV2AVshInstruction *inst)
{
    const NV2AVshSrcOperand *C = &inst->ilu_src;

    if (inst->ilu_op == NV2A_VSH_ILU_NOP)
        return 0;
    sb_append(sb, "        float  ic = ");
    emit_source(sb, C, 1);
    sb_append(sb, ";\n");
    switch (inst->ilu_op) {
    case NV2A_VSH_ILU_MOV:
        sb_append(sb, "        vec4 ilu = ");
        emit_source(sb, C, 0);
        sb_append(sb, ";\n");
        break;
    case NV2A_VSH_ILU_RCP:
        sb_append(sb, "        vec4 ilu = vec4(1.0 / ic);\n");
        break;
    case NV2A_VSH_ILU_RCC:
        sb_append(sb,
            "        float  icr = abs(1.0 / ic);\n"
            "        icr = (icr <= 1.84467e+19) ? max(icr, 5.42101e-20) : 1.84467e+19;\n"
            "        vec4 ilu = vec4((floatBitsToUint(ic) >> 31) != 0u ? -icr : icr);\n");
        break;
    case NV2A_VSH_ILU_RSQ:
        sb_append(sb, "        vec4 ilu = vec4(inversesqrt(abs(ic)));\n");
        break;
    case NV2A_VSH_ILU_EXP:
        sb_append(sb,
            "        float  ief = floor(ic);\n"
            "        vec4 ilu = vec4(exp2(ief), ic - ief, exp2(ic), 1.0);\n");
        break;
    case NV2A_VSH_ILU_LOG:
        sb_append(sb,
            "        float  ilt = abs(ic);\n"
            "        float  ile = floor(log2(ilt));\n"
            "        vec4 ilu = (ilt == 0.0)\n"
            "            ? vec4(-uintBitsToFloat(0x7F800000u), 1.0, -uintBitsToFloat(0x7F800000u), 1.0)\n"
            "            : vec4(ile, ilt / exp2(ile), log2(ilt), 1.0);\n");
        break;
    case NV2A_VSH_ILU_LIT:
        sb_append(sb, "        vec4 ilc = ");
        emit_source(sb, C, 0);
        sb_append(sb, ";\n"
            "        float  ilp = clamp(ilc.w, -127.9961, 127.9961);\n"
            "        vec4 ilu = vec4(1.0, max(ilc.x, 0.0),\n"
            "            ilc.x > 0.0 ? pow(max(ilc.y, 0.0), ilp) : 0.0, 1.0);\n");
        break;
    default:
        sb_append(sb, "        vec4 ilu = vec4(0.0);\n");
        break;
    }
    return 1;
}

int d3d8_vsh_generate_glsl(const NV2AVshProgram *program, unsigned flags,
                          char *buf, int bufsize)
{
    StrBuf sb;
    int i;
    uint16_t inputs = program->inputs_read;

    sb_init(&sb, buf, bufsize);
    sb_append(&sb, "%s", (flags & D3D8_GLSL_CLIP01)
                         ? D3D8_GLSL_PROLOGUE(D3D8_GLSL_DEF_CLIP01) : D3D8_GLSL_PROLOGUE(""));
    sb_append(&sb,
        "/* Auto-generated NV2A vertex program (GLSL ES) */\n"
        "layout(std140) uniform VshC { vec4 c[%d]; };\n"
        "layout(std140) uniform VpConsts {\n"
        "    vec4 vp_scale; vec4 vp_off;\n"
        "    vec4 fog_param;   /* SET_FOG_PARAMS[0], [1] */\n"
        "    uvec4 fog_ctl;    /* enable, 0 linear/1 exp/2 exp2, abs, inf/NaN result */\n"
        /* spec_ctl.z: depth test off, so no far-plane clip; .w: W-buffered
         * depth (epilogue below). */
        "    uvec4 spec_ctl;   /* x: specular on, y: alpha from material */\n"
        "%s"
        "} vp;\n"
        D3D8_GLSL_VOUT
        D3D8_GLSL_VARYINGS("out"), NV2A_VS_MAX_CONSTANTS,
        (flags & D3D8_GLSL_VIN_SWZ) ? "    uvec4 vin_swz;    /* x: inputs read .zyxw */\n" : "");
    for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
        if (inputs & (1u << i))
            sb_append(&sb, "layout(location = %d) in vec4 %s%d;\n", i,
                      (flags & D3D8_GLSL_VIN_SWZ) ? "a_v" : "v", i);
    sb_append(&sb,
        /* As the MSL: NV2A's MUL gives 0 when either operand is 0, even
         * against inf (xemu's _MUL), where IEEE gives NaN; nv_mad keeps
         * a * b + c in one expression, its zero case 0 + c; colours are
         * NaN -> 1 before the clamp, NaN by its bits. */
        "vec4 nv_mul(vec4 a, vec4 b) {\n"
        "    return mix(mix(a * b, vec4(0.0), equal(a, vec4(0.0))), vec4(0.0), equal(b, vec4(0.0)));\n"
        "}\n"
        "vec4 nv_mad(vec4 a, vec4 b, vec4 c) {\n"
        "    vec4 z = vec4(0.0) + c;\n"
        "    return mix(mix(a * b + c, z, equal(a, vec4(0.0))), z, equal(b, vec4(0.0)));\n"
        "}\n"
        "vec4 nv_col(vec4 x) {\n"
        "    bvec4 isn = greaterThan(floatBitsToUint(x) & 0x7FFFFFFFu, uvec4(0x7F800000u));\n"
        "    return clamp(mix(x, vec4(1.0), isn), 0.0, 1.0);\n"
        "}\n"
        "void main() {\n");
    if (flags & D3D8_GLSL_VIN_SWZ)
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
            if (inputs & (1u << i))
                sb_append(&sb, "    vec4 v%d = (vp.vin_swz.x & %uu) != 0u ? a_v%d.zyxw : a_v%d;\n",
                          i, 1u << i, i, i);
    for (i = 0; i <= 12; i++)
        sb_append(&sb, "    vec4 R%d = vec4(0.0);\n", i);
    sb_append(&sb, "    int a0 = 0;\n");
    sb_append(&sb,
        "    /* Output registers, (0,0,0,1) until written, as on hardware */\n"
        "    vec4 oPos = vec4(0,0,0,1);\n"
        "    vec4 oD0  = vec4(0,0,0,1);\n"
        "    vec4 oD1  = vec4(0,0,0,1);\n"
        "    vec4 oFog = vec4(0,0,0,1);\n"
        "    vec4 oPts = vec4(0,0,0,1);\n"
        "    vec4 oB0  = vec4(0,0,0,1);\n"
        "    vec4 oB1  = vec4(0,0,0,1);\n"
        "    vec4 oT0  = vec4(0,0,0,1);\n"
        "    vec4 oT1  = vec4(0,0,0,1);\n"
        "    vec4 oT2  = vec4(0,0,0,1);\n"
        "    vec4 oT3  = vec4(0,0,0,1);\n"
        "#define R12 oPos\n");
    sb_append(&sb, "    /* --- Program body (%d instructions) --- */\n", program->length);
    for (i = 0; i < program->length; i++) {
        const NV2AVshInstruction *inst = &program->insns[i];
        int m, u;
        sb_append(&sb, "    { /* Instruction %d */\n", i);
        m = emit_mac_op(&sb, inst);
        u = emit_ilu_op(&sb, inst);
        if (m)
            emit_dest_assign(&sb, &inst->mac_dst, "mac");
        if (u)
            emit_dest_assign(&sb, &inst->ilu_dst, "ilu");
        if (inst->mac_op == NV2A_VSH_MAC_ARL)
            sb_append(&sb, "        a0 = a0n;\n");
        sb_append(&sb, "    }\n");
    }
    sb_append(&sb, "#undef R12\n    VOut o;\n");
    if (flags & D3D8_GLSL_SCREEN_SPACE) {
        /* As the HLSL: onto the NV2A's 1/16-pixel grid (nv2a_screen_snap),
         * pixels -> NDC, z -> [0,1], times w again so the rasteriser's
         * divide gives perspective-correct interpolation. */
        sb_append(&sb,
            "    oPos.xy = trunc(oPos.xy * 16.0) / 16.0;\n"
            /* A flat (w 1) tie on a guest pixel centre into its host
             * block (nv2a_vp_tie_fill); 0 at stock. */
            "    oPos.xy -= vp.vp_off.zw * vec2(equal(fract(oPos.xy), vec2(0.5)))\n"
            "             * float(oPos.w == 1.0);\n"
            /* w 0 (a program that never divided) and +inf (the
             * reciprocal of a pre-transformed vertex's 0 RHW: 2D
             * quads, movies) both draw at w 1, as the CPU path does
             * (nv2a_pb_exec.c, upstream b43e8dbf); +inf made every
             * coordinate NaN and the triangle vanished. By bits, as
             * the fog test below: vkd3d has no isinf. */
            "    float  pw = (oPos.w == 0.0 || floatBitsToUint(oPos.w) == 0x7F800000u)\n"
            "                ? 1.0 : oPos.w;\n"
            "    o.pos = vec4((oPos.xy * vp.vp_scale.xy + vp.vp_off.xy) * pw,\n"
            "                   oPos.z * vp.vp_scale.z * pw, pw);\n"
            /* The NV2A culls beyond zmax only with the depth test on (the CPU
             * path's far plane, nv2a_pb_exec.c); GL always clips at z > w.
             * Capping z at w keeps the near plane and drops the far one. */
            "    if (vp.spec_ctl.z != 0u) o.pos.z = min(o.pos.z, o.pos.w);\n"
            /* A W-buffered batch (nv2a_w_depth_on): the fragment writes its
             * depth from zw, the clip w (perspective-interpolated, so the
             * true w there), and culls on the clip range itself, as the
             * NV2A does. z/w 0.5 keeps the near and far clip from
             * firing on z (0 after the 2z - w epilogue); w <= 0 is still
             * clipped. */
            "    o.zw = pw;\n"
            "    if (vp.spec_ctl.w != 0u) o.pos.z = 0.5 * o.pos.w;\n"
            "    {\n"
            "        float fd = oFog.x, ff = 1.0;\n"
            "        if (vp.fog_ctl.x != 0u) {\n"
            "            if (vp.fog_ctl.y == 0u)      ff = vp.fog_param.x + fd * vp.fog_param.y - 1.0;\n"
            "            else if (vp.fog_ctl.y == 1u) ff = vp.fog_param.x + exp2(fd * vp.fog_param.y * 16.0) - 1.5;\n"
            "            else ff = vp.fog_param.x + exp2(-fd * fd * vp.fog_param.y * vp.fog_param.y * 32.0) - 1.5;\n"
            "            if (vp.fog_ctl.z != 0u) ff = abs(ff);\n"
            "            if ((floatBitsToUint(fd) & 0x7FFFFFFFu) == 0x7F800000u\n"
            "                    || (floatBitsToUint(ff) & 0x7FFFFFFFu) > 0x7F800000u)\n"
            "                ff = vp.fog_ctl.w != 0u ? 1.0 : 0.0;\n"
            "        }\n"
            "        oFog = vec4(ff);\n"
            "        if (vp.spec_ctl.x == 0u) oD1 = vec4(0, 0, 0, 1);\n"
            "        else if (vp.spec_ctl.y == 0u) oD1.w = 1.0;\n"
            "    }\n");
    } else {
        sb_append(&sb, "    o.pos = oPos;\n    o.zw = oPos.w;\n");
    }
    sb_append(&sb,
        "    o.d0 = nv_col(oD0);\n"
        "    o.d1 = nv_col(oD1);\n"
        "    o.t0 = oT0; o.t1 = oT1; o.t2 = oT2; o.t3 = oT3;\n"
        "    o.fog = oFog.x;\n"
        "    o.psize = oPts.x;\n"
        D3D8_GLSL_VOUT_END
        "}\n");
    return sb.overflow ? -1 : sb.pos;
}
