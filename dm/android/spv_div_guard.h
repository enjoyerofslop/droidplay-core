// Guard integer-gated normalized reciprocal blocks (if (count > 0) { inv = 1.0f / weight; ... }) against zero/subnormal weight.
// When a volumetric raymarch takes steps through empty density, count > 0 but weight <= FLT_MIN; 1.0f / weight becomes +Inf
// and (+Inf * 0.0f) injects NaN into clustered lighting / bloom, causing screen-wide white blowout on Adreno (Turnip & Qualcomm).
// Narrows the branch condition to (count > 0 && (|weight| > FLT_MIN)) only when:
//   1) the divisor variable is proven initialized on every CFG path from function entry to the selection, and
//   2) the guarded branch (and any else fallback) has no unrelated observable writes or side effects.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { SPV_DIV_GUARD_EXTRA = 256u };

static inline int spv_dg_is_side_effect_op(uint32_t op) {
    if (op == 57u || op == 63u || op == 64u) return 1;            // OpFunctionCall, OpCopyMemory, OpCopyMemorySized
    if (op == 224u || op == 225u) return 1;                       // OpControlBarrier, OpMemoryBarrier
    if (op >= 218u && op <= 221u) return 1;                       // OpEmit* / OpEnd*
    if (op >= 227u && op <= 245u) return 1;                       // OpAtomic* / OpDemoteToHelperInvocation (238)
    if (op == 252u || op == 253u || op == 254u || op == 4416u) return 1; // OpKill, OpReturn*, OpTerminateInvocation
    if (op == 5606u || op == 6035u) return 1;                     // OpAtomicFAddEXT, OpAtomicFMin/MaxEXT
    return 0;
}

static inline int spv_dg_has_result_id(uint32_t op, uint32_t n) {
    if (n < 3u) return 0;
    switch (op) {
        case 56u: case 62u: case 63u: case 64u: case 99u:
        case 218u: case 219u: case 220u: case 221u:
        case 224u: case 225u: case 238u:
        case 246u: case 247u: case 248u: case 249u: case 250u: case 251u:
        case 252u: case 253u: case 254u: case 255u: case 4416u:
            return 0;
        default:
            return 1;
    }
}

static inline uint32_t *spv_div_guard(const uint32_t *w, uint32_t nw, uint32_t *onw) {
    if (onw) *onw = 0;
    if (!w || nw < 5 || w[0] != 0x07230203u) return NULL;
    uint32_t bound = w[3];
    if (!bound || bound > (1u << 22)) return NULL;

    uint32_t fn = 0, f32 = 0, bt = 0, c1 = 0, cmin = 0, cnmin = 0;
    uint32_t *offs = malloc((size_t)nw * sizeof(uint32_t));
    // tag bits: 0: ptr->Function f32, 1: int32, 2: c0 int, 3: ptr->Function bool,
    //           4: Function f32 var, 5: Function bool var, 6: Function var has initializer
    uint8_t *tag = calloc(bound, 1);
    uint32_t *def_at = calloc(bound, sizeof(uint32_t));
    uint32_t *fn_base = calloc(bound, sizeof(uint32_t));
    uint32_t *lbl_inst = calloc(bound, sizeof(uint32_t));
    uint32_t *lbl_blk = calloc(bound, sizeof(uint32_t));
    uint8_t *taint = calloc(bound, 1);
    uint8_t *read_out = calloc(bound, 1);
    uint8_t *then_wr = calloc(bound, 1);
    if (!offs || !tag || !def_at || !fn_base || !lbl_inst || !lbl_blk || !taint || !read_out || !then_wr) {
        free(offs); free(tag); free(def_at); free(fn_base); free(lbl_inst); free(lbl_blk);
        free(taint); free(read_out); free(then_wr);
        return NULL;
    }

    uint32_t ni = 0, fdiv_one_cand = 0;
    for (uint32_t i = 5; i < nw; ) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xffffu;
        if (!n || i + n > nw) {
            free(offs); free(tag); free(def_at); free(fn_base); free(lbl_inst); free(lbl_blk);
            free(taint); free(read_out); free(then_wr);
            return NULL;
        }
        offs[ni++] = i;
        if (!fn && op == 54u) fn = ni - 1u;
        if (!fn) {
            if (op == 20u && n == 2u) bt = w[i + 1];
            else if (op == 21u && n == 4u && w[i + 2] == 32u && w[i + 1] < bound) tag[w[i + 1]] |= 2u;
            else if (op == 22u && n == 3u && w[i + 2] == 32u) f32 = w[i + 1];
            else if (op == 32u && n == 4u && w[i + 2] == 7u && w[i + 1] < bound) {
                if (f32 && w[i + 3] == f32) tag[w[i + 1]] |= 1u;
                else if (bt && w[i + 3] == bt) tag[w[i + 1]] |= 8u;
            } else if (op == 43u && n == 4u && w[i + 2] < bound) {
                if (f32 && w[i + 1] == f32) {
                    if (w[i + 3] == 0x3f800000u) c1 = w[i + 2];
                    else if (w[i + 3] == 0x00800000u) cmin = w[i + 2];
                    else if (w[i + 3] == 0x80800000u) cnmin = w[i + 2];
                } else if (w[i + 1] < bound && (tag[w[i + 1]] & 2u) && w[i + 3] == 0u) {
                    tag[w[i + 2]] |= 4u;
                }
            }
        } else if (op == 136u && n == 5u && f32 && c1 && w[i + 1] == f32 && w[i + 3] == c1) {
            fdiv_one_cand = 1u;
        }
        i += n;
    }

    if (!fn || !f32 || !bt || !c1 || !fdiv_one_cand) {
        free(offs); free(tag); free(def_at); free(fn_base); free(lbl_inst); free(lbl_blk);
        free(taint); free(read_out); free(then_wr);
        return NULL;
    }

    typedef struct { uint32_t insert_at, rewrite_inst, rewrite_op_idx, cond_id, den_ptr; } patch_t;
    patch_t patches[16];
    int npatch = 0;

    for (uint32_t f = fn; f < ni && npatch < 16; ) {
        if ((w[offs[f]] & 0xffffu) != 54u) { f++; continue; }
        uint32_t fe = f + 1u;
        while (fe < ni && (w[offs[fe]] & 0xffffu) != 56u) fe++;
        if (fe >= ni) break;

        uint32_t fn_len = fe - f;
        uint32_t nb = 0;
        for (uint32_t k = f + 1u; k < fe; k++) {
            if ((w[offs[k]] & 0xffffu) == 248u && (w[offs[k]] >> 16) >= 2u) nb++;
        }
        if (!nb) { f = fe + 1u; continue; }

        uint32_t *blk_start = malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *blk_end = malloc((size_t)nb * sizeof(uint32_t));
        uint32_t *inst_blk = malloc((size_t)fn_len * sizeof(uint32_t));
        uint8_t *bvis = malloc((size_t)nb);
        uint8_t *in_then = malloc((size_t)nb);
        uint8_t *in_else = malloc((size_t)nb);
        uint8_t *blk_stores_den = malloc((size_t)nb);
        uint32_t *bfs_q = malloc((size_t)nb * sizeof(uint32_t));
        if (!blk_start || !blk_end || !inst_blk || !bvis || !in_then || !in_else || !blk_stores_den || !bfs_q) {
            free(blk_start); free(blk_end); free(inst_blk); free(bvis);
            free(in_then); free(in_else); free(blk_stores_den); free(bfs_q);
            break;
        }

        // First pass inside this function: build basic blocks, map labels, Function vars, and defs.
        uint32_t cur_b = 0xffffffffu;
        for (uint32_t k = f + 1u; k < fe; k++) {
            uint32_t p = offs[k], op = w[p] & 0xffffu, n = w[p] >> 16;
            if (op == 248u && n >= 2u && w[p + 1] < bound) {
                if (cur_b != 0xffffffffu) blk_end[cur_b] = k;
                cur_b = (cur_b == 0xffffffffu) ? 0u : (cur_b + 1u);
                blk_start[cur_b] = k;
                blk_end[cur_b] = fe;
                lbl_inst[w[p + 1]] = k;
                lbl_blk[w[p + 1]] = cur_b + 1u;
            }
            inst_blk[k - f] = cur_b;
            if (op == 59u && n >= 4u && w[p + 3] == 7u && w[p + 1] < bound && w[p + 2] < bound) {
                uint32_t id = w[p + 2];
                if (tag[w[p + 1]] & 1u) tag[id] |= 16u;
                else if (tag[w[p + 1]] & 8u) tag[id] |= 32u;
                if (n >= 5u) tag[id] |= 64u;
                fn_base[id] = id;
                def_at[id] = k;
            } else if ((op == 65u || op == 66u || op == 67u || op == 83u) && n >= 4u && w[p + 2] < bound && w[p + 3] < bound) {
                if (fn_base[w[p + 3]]) fn_base[w[p + 2]] = fn_base[w[p + 3]];
                def_at[w[p + 2]] = k;
            } else if (spv_dg_has_result_id(op, n) && w[p + 2] < bound) {
                def_at[w[p + 2]] = k;
            }
        }
        if (cur_b != 0xffffffffu) blk_end[cur_b] = fe;

        // Second pass inside this function: match integer-guarded branch -> 1.0f / den_ptr in then-block.
        for (uint32_t m = f + 1u; m + 1u < fe && npatch < 16; m++) {
            uint32_t pm = offs[m], pb = offs[m + 1u];
            if ((w[pm] & 0xffffu) != 247u || (w[pm] >> 16) < 3u) continue;
            if ((w[pb] & 0xffffu) != 250u || (w[pb] >> 16) < 4u) continue;
            uint32_t merge_lbl = w[pm + 1], cond_b = w[pb + 1], t_lbl = w[pb + 2], f_lbl = w[pb + 3];
            if (merge_lbl >= bound || !lbl_blk[merge_lbl]) continue;
            if (cond_b >= bound || def_at[cond_b] < f) continue;

            uint32_t then_lbl = 0, other_lbl = 0, insert_at = m, rewrite_inst = m + 1u, rewrite_op_idx = 1u, cond_pos = cond_b;
            uint32_t not_k = def_at[cond_b], not_p = offs[not_k];
            if (not_k < m && m - not_k <= 12u && (w[not_p] & 0xffffu) == 168u && (w[not_p] >> 16) == 4u && w[not_p + 1] == bt) {
                if (f_lbl == merge_lbl || f_lbl >= bound || lbl_inst[f_lbl] <= m || lbl_inst[f_lbl] >= fe) continue;
                then_lbl = f_lbl; other_lbl = t_lbl; cond_pos = w[not_p + 3];
                insert_at = not_k; rewrite_inst = not_k; rewrite_op_idx = 3u;
            } else {
                if (t_lbl == merge_lbl || t_lbl >= bound || lbl_inst[t_lbl] <= m || lbl_inst[t_lbl] >= fe) continue;
                then_lbl = t_lbl; other_lbl = f_lbl;
            }
            if (other_lbl >= bound || !lbl_blk[other_lbl]) continue;
            if (inst_blk[insert_at - f] != inst_blk[m - f]) continue;
            if (cond_pos >= bound || def_at[cond_pos] < f || def_at[cond_pos] > insert_at || insert_at - def_at[cond_pos] > 10u) continue;

            uint32_t ck = def_at[cond_pos], cp = offs[ck];
            uint32_t cop = w[cp] & 0xffffu;
            if (cop == 61u && (w[cp] >> 16) >= 4u && w[cp + 1] == bt && w[cp + 3] < bound && (tag[w[cp + 3]] & 32u)) {
                if (ck == 0u) continue;
                uint32_t sp = offs[ck - 1u];
                if ((w[sp] & 0xffffu) != 62u || (w[sp] >> 16) < 3u || w[sp + 1] != w[cp + 3] || w[sp + 2] >= bound) continue;
                uint32_t cmp_k = def_at[w[sp + 2]];
                if (cmp_k >= ck || ck - cmp_k > 6u) continue;
                cp = offs[cmp_k]; cop = w[cp] & 0xffffu;
            }
            // Integer count > 0 or != 0 comparison against integer 0.
            if ((cop != 173u && cop != 172u && cop != 171u) || (w[cp] >> 16) != 5u || w[cp + 1] != bt) continue;
            uint32_t lhs = w[cp + 3], rhs = w[cp + 4];
            if (rhs >= bound || !(tag[rhs] & 4u)) {
                if (cop != 171u || lhs >= bound || !(tag[lhs] & 4u)) continue;
            }

            // Inspect entry basic block of then_lbl for 1.0f / weight_ptr -> inv, feeding an OpFMul.
            uint32_t then_b = lbl_blk[then_lbl] - 1u;
            uint32_t tk = blk_start[then_b] + 1u, lim = blk_end[then_b];
            if (lim > tk + 48u) lim = tk + 48u;
            uint32_t den_ptr = 0, div_id = 0, div_k = 0;
            for (uint32_t k = tk; k < lim; k++) {
                uint32_t p = offs[k], op = w[p] & 0xffffu, n = w[p] >> 16;
                if (op >= 246u && op <= 255u) break;
                if (op == 136u && n == 5u && w[p + 1] == f32 && w[p + 3] == c1) {
                    uint32_t dv = w[p + 4];
                    if (dv < bound && def_at[dv] >= tk && def_at[dv] < k) {
                        uint32_t lp = offs[def_at[dv]];
                        if ((w[lp] & 0xffffu) == 61u && (w[lp] >> 16) >= 4u && w[lp + 1] == f32 && w[lp + 3] < bound && (tag[w[lp + 3]] & 16u)) {
                            uint32_t candidate_ptr = w[lp + 3];
                            int clobbered = 0;
                            for (uint32_t c = tk; c < k; c++) {
                                uint32_t pc = offs[c];
                                if ((w[pc] & 0xffffu) == 62u && (w[pc] >> 16) >= 3u && w[pc + 1] == candidate_ptr) { clobbered = 1; break; }
                            }
                            if (!clobbered) { den_ptr = candidate_ptr; div_id = w[p + 2]; div_k = k; break; }
                        }
                    }
                }
            }
            if (!den_ptr) continue;

            // 1. Prove den_ptr is definitely initialized on EVERY CFG path from function entry to insert_at.
            uint32_t sel_b = inst_blk[insert_at - f];
            if (sel_b == 0xffffffffu) continue;
            int def_init = (tag[den_ptr] & 64u) != 0;
            if (!def_init) {
                for (uint32_t k = blk_start[sel_b]; k < insert_at; k++) {
                    uint32_t p = offs[k];
                    if ((w[p] & 0xffffu) == 62u && (w[p] >> 16) >= 3u && w[p + 1] == den_ptr) { def_init = 1; break; }
                }
            }
            if (!def_init && sel_b != 0u) {
                memset(blk_stores_den, 0, nb);
                for (uint32_t b = 0; b < nb; b++) {
                    if (b == sel_b) continue;
                    for (uint32_t k = blk_start[b]; k < blk_end[b]; k++) {
                        uint32_t p = offs[k];
                        if ((w[p] & 0xffffu) == 62u && (w[p] >> 16) >= 3u && w[p + 1] == den_ptr) {
                            blk_stores_den[b] = 1;
                            break;
                        }
                    }
                }
                // Check if sel_b is reachable from entry block 0 without passing through any block storing den_ptr.
                memset(bvis, 0, nb);
                uint32_t qh = 0, qt = 0;
                int uninit_path = 0, cfg_ok = 1;
                if (!blk_stores_den[0]) { bvis[0] = 1; bfs_q[qt++] = 0; }
                while (qh < qt && !uninit_path && cfg_ok) {
                    uint32_t b = bfs_q[qh++];
                    if (b == sel_b) { uninit_path = 1; break; }
                    if (blk_end[b] <= blk_start[b]) { cfg_ok = 0; break; }
                    uint32_t tp = offs[blk_end[b] - 1u], top = w[tp] & 0xffffu, tn = w[tp] >> 16;
                    if (top == 249u && tn >= 2u) {
                        uint32_t l = w[tp + 1];
                        if (l >= bound || !lbl_blk[l]) { cfg_ok = 0; break; }
                        uint32_t sb = lbl_blk[l] - 1u;
                        if (sb == sel_b) { uninit_path = 1; break; }
                        if (!blk_stores_den[sb] && !bvis[sb]) { bvis[sb] = 1; bfs_q[qt++] = sb; }
                    } else if (top == 250u && tn >= 4u) {
                        uint32_t ls[2] = {w[tp + 2], w[tp + 3]};
                        for (int s = 0; s < 2; s++) {
                            if (ls[s] >= bound || !lbl_blk[ls[s]]) { cfg_ok = 0; break; }
                            uint32_t sb = lbl_blk[ls[s]] - 1u;
                            if (sb == sel_b) { uninit_path = 1; break; }
                            if (!blk_stores_den[sb] && !bvis[sb]) { bvis[sb] = 1; bfs_q[qt++] = sb; }
                        }
                    } else if (top == 251u && tn >= 3u) {
                        uint32_t dl = w[tp + 2];
                        if (dl >= bound || !lbl_blk[dl]) { cfg_ok = 0; break; }
                        uint32_t sb = lbl_blk[dl] - 1u;
                        if (sb == sel_b) { uninit_path = 1; break; }
                        if (!blk_stores_den[sb] && !bvis[sb]) { bvis[sb] = 1; bfs_q[qt++] = sb; }
                        for (uint32_t si = 4u; si < tn; si += 2u) {
                            uint32_t cl = w[tp + si];
                            if (cl >= bound || !lbl_blk[cl]) { cfg_ok = 0; break; }
                            uint32_t cb = lbl_blk[cl] - 1u;
                            if (cb == sel_b) { uninit_path = 1; break; }
                            if (!blk_stores_den[cb] && !bvis[cb]) { bvis[cb] = 1; bfs_q[qt++] = cb; }
                        }
                    } else if (top == 252u || top == 253u || top == 254u || top == 255u || top == 4416u) {
                        // terminal block
                    } else {
                        cfg_ok = 0;
                    }
                }
                if (cfg_ok && !uninit_path) def_init = 1;
            }
            if (!def_init) continue;

            // Confirm div_id (directly or stored to a Function f32 var) scales an OpFMul shortly after.
            uint32_t div_var = 0; int scaled = 0;
            for (uint32_t k = div_k + 1u; k < lim && k <= div_k + 24u; k++) {
                uint32_t p = offs[k], op = w[p] & 0xffffu, n = w[p] >> 16;
                if (op >= 246u && op <= 255u) break;
                if (op == 62u && n >= 3u && w[p + 2] == div_id && w[p + 1] < bound && (tag[w[p + 1]] & 16u)) {
                    div_var = w[p + 1];
                } else if (op == 61u && n >= 4u && w[p + 1] == f32 && w[p + 3] == div_var && div_var) {
                    uint32_t ld_id = w[p + 2];
                    for (uint32_t u = k + 1u; u < lim && u <= k + 8u; u++) {
                        uint32_t pu = offs[u];
                        if ((w[pu] & 0xffffu) == 133u && (w[pu] >> 16) == 5u && (w[pu + 3] == ld_id || w[pu + 4] == ld_id)) { scaled = 1; break; }
                    }
                    if (scaled) break;
                } else if (op == 133u && n == 5u && (w[p + 3] == div_id || w[p + 4] == div_id)) {
                    scaled = 1; break;
                }
            }
            if (!scaled) continue;

            // 2. Collect the full then-region (all blocks reachable from then_lbl before merge_lbl)
            //    and prove narrowing the branch skips NO unrelated observable writes or side effects.
            uint32_t merge_b = lbl_blk[merge_lbl] - 1u;
            memset(in_then, 0, nb);
            int safe = 1;
            {
                uint32_t qh = 0, qt = 0;
                in_then[then_b] = 1; bfs_q[qt++] = then_b;
                while (qh < qt && safe) {
                    uint32_t b = bfs_q[qh++];
                    if (b == sel_b || blk_end[b] <= blk_start[b]) { safe = 0; break; }
                    for (uint32_t k = blk_start[b]; k < blk_end[b]; k++) {
                        uint32_t op = w[offs[k]] & 0xffffu;
                        if (spv_dg_is_side_effect_op(op)) { safe = 0; break; }
                    }
                    if (!safe) break;
                    uint32_t tp = offs[blk_end[b] - 1u], top = w[tp] & 0xffffu, tn = w[tp] >> 16;
                    if (top == 249u && tn >= 2u) {
                        uint32_t l = w[tp + 1];
                        if (l >= bound || !lbl_blk[l]) { safe = 0; break; }
                        uint32_t sb = lbl_blk[l] - 1u;
                        if (sb != merge_b && !in_then[sb]) { in_then[sb] = 1; bfs_q[qt++] = sb; }
                    } else if (top == 250u && tn >= 4u) {
                        uint32_t ls[2] = {w[tp + 2], w[tp + 3]};
                        for (int s = 0; s < 2; s++) {
                            if (ls[s] >= bound || !lbl_blk[ls[s]]) { safe = 0; break; }
                            uint32_t sb = lbl_blk[ls[s]] - 1u;
                            if (sb != merge_b && !in_then[sb]) { in_then[sb] = 1; bfs_q[qt++] = sb; }
                        }
                    } else if (top == 251u && tn >= 3u) {
                        uint32_t dl = w[tp + 2];
                        if (dl >= bound || !lbl_blk[dl]) { safe = 0; break; }
                        uint32_t sb = lbl_blk[dl] - 1u;
                        if (sb != merge_b && !in_then[sb]) { in_then[sb] = 1; bfs_q[qt++] = sb; }
                        for (uint32_t si = 4u; si < tn; si += 2u) {
                            uint32_t cl = w[tp + si];
                            if (cl >= bound || !lbl_blk[cl]) { safe = 0; break; }
                            uint32_t cb = lbl_blk[cl] - 1u;
                            if (cb != merge_b && !in_then[cb]) { in_then[cb] = 1; bfs_q[qt++] = cb; }
                        }
                    } else {
                        safe = 0;
                    }
                }
            }
            if (!safe) continue;

            // Propagate dataflow taint from div_id inside in_then.
            // Track earliest tainted store index per Function var so pre-store loads are not falsely tainted.
            memset(taint, 0, bound);
            memset(read_out, 0, bound);
            memset(then_wr, 0, bound);
            uint32_t *taint_at = calloc(bound, sizeof(uint32_t));
            if (!taint_at) { safe = 0; }
            taint[div_id] = 1;
            for (int iter = 0; iter < 16 && safe; iter++) {
                int changed = 0;
                for (uint32_t b = 0; b < nb; b++) {
                    if (!in_then[b]) continue;
                    for (uint32_t k = blk_start[b]; k < blk_end[b]; k++) {
                        uint32_t p = offs[k], op = w[p] & 0xffffu, n = w[p] >> 16;
                        if (op == 62u && n >= 3u && w[p + 1] < bound && w[p + 2] < bound) {
                            uint32_t bv = fn_base[w[p + 1]];
                            if (bv && taint[w[p + 2]] && (!taint_at[bv] || k < taint_at[bv])) {
                                taint_at[bv] = k;
                                taint[bv] = 1;
                                changed = 1;
                            }
                        } else if (op == 61u && n >= 4u && w[p + 2] < bound && w[p + 3] < bound) {
                            uint32_t bv = fn_base[w[p + 3]];
                            if (((bv && taint_at[bv] && k > taint_at[bv]) || (!bv && taint[w[p + 3]])) && !taint[w[p + 2]]) {
                                taint[w[p + 2]] = 1;
                                changed = 1;
                            }
                        } else if (spv_dg_has_result_id(op, n) && w[p + 2] < bound && !taint[w[p + 2]]) {
                            int hit = 0;
                            if (op == 12u) {
                                for (uint32_t j = 5u; j < n; j++) if (w[p + j] < bound && taint[w[p + j]]) { hit = 1; break; }
                            } else if (op == 81u && n >= 4u) {
                                if (w[p + 3] < bound && taint[w[p + 3]]) hit = 1;
                            } else if ((op == 79u || op == 82u) && n >= 5u) {
                                if ((w[p + 3] < bound && taint[w[p + 3]]) || (w[p + 4] < bound && taint[w[p + 4]])) hit = 1;
                            } else if (op == 245u) {
                                for (uint32_t j = 3u; j + 1u < n; j += 2u) if (w[p + j] < bound && taint[w[p + j]]) { hit = 1; break; }
                            } else {
                                for (uint32_t j = 3u; j < n; j++) if (w[p + j] < bound && taint[w[p + j]]) { hit = 1; break; }
                            }
                            if (hit) { taint[w[p + 2]] = 1; changed = 1; }
                        }
                    }
                }
                if (!changed) break;
            }
            free(taint_at);
            if (!safe) continue;

            // Record which Function variables are read (or escaped) outside in_then.
            for (uint32_t b = 0; b < nb; b++) {
                if (in_then[b]) continue;
                for (uint32_t k = blk_start[b]; k < blk_end[b]; k++) {
                    uint32_t p = offs[k], op = w[p] & 0xffffu, n = w[p] >> 16;
                    if (op == 61u && n >= 4u && w[p + 3] < bound && fn_base[w[p + 3]]) {
                        read_out[fn_base[w[p + 3]]] = 1;
                    } else if (op == 57u && n >= 4u) {
                        for (uint32_t j = 4u; j < n; j++)
                            if (w[p + j] < bound && fn_base[w[p + j]]) read_out[fn_base[w[p + j]]] = 1;
                    }
                }
            }

            // Reject if any observable write inside in_then does not depend on div_id.
            for (uint32_t b = 0; b < nb && safe; b++) {
                if (!in_then[b]) continue;
                for (uint32_t k = blk_start[b]; k < blk_end[b]; k++) {
                    uint32_t p = offs[k], op = w[p] & 0xffffu, n = w[p] >> 16;
                    if (op == 62u && n >= 3u) {
                        uint32_t ptr = w[p + 1], val = w[p + 2];
                        if (ptr >= bound || val >= bound) { safe = 0; break; }
                        uint32_t bv = fn_base[ptr];
                        if (!bv) {
                            // Non-Function (StorageBuffer / Output / Private / Workgroup / etc.) write.
                            if (!taint[val]) { safe = 0; break; }
                        } else {
                            then_wr[bv] = 1;
                            if (read_out[bv] && !taint[val]) { safe = 0; break; }
                        }
                    } else if (op == 99u && n >= 4u) {
                        if (w[p + 3] >= bound || !taint[w[p + 3]]) { safe = 0; break; }
                    }
                }
            }
            if (!safe) continue;

            // If there is a non-empty else branch, ensure redirecting |weight| <= FLT_MIN to it
            // only writes fallback values to Function variables that in_then also writes (no unrelated side effects).
            if (other_lbl != merge_lbl) {
                uint32_t else_b = lbl_blk[other_lbl] - 1u;
                memset(in_else, 0, nb);
                uint32_t qh = 0, qt = 0;
                in_else[else_b] = 1; bfs_q[qt++] = else_b;
                while (qh < qt && safe) {
                    uint32_t b = bfs_q[qh++];
                    if (in_then[b] || b == sel_b || blk_end[b] <= blk_start[b]) { safe = 0; break; }
                    for (uint32_t k = blk_start[b]; k < blk_end[b]; k++) {
                        uint32_t p = offs[k], op = w[p] & 0xffffu, n = w[p] >> 16;
                        if (spv_dg_is_side_effect_op(op) || op == 99u) { safe = 0; break; }
                        if (op == 62u && n >= 3u) {
                            uint32_t ptr = w[p + 1];
                            if (ptr >= bound || !fn_base[ptr]) { safe = 0; break; }
                            uint32_t bv = fn_base[ptr];
                            if (read_out[bv] && !then_wr[bv]) { safe = 0; break; }
                        }
                    }
                    if (!safe) break;
                    uint32_t tp = offs[blk_end[b] - 1u], top = w[tp] & 0xffffu, tn = w[tp] >> 16;
                    if (top == 249u && tn >= 2u) {
                        uint32_t l = w[tp + 1];
                        if (l >= bound || !lbl_blk[l]) { safe = 0; break; }
                        uint32_t sb = lbl_blk[l] - 1u;
                        if (sb != merge_b && !in_else[sb]) { in_else[sb] = 1; bfs_q[qt++] = sb; }
                    } else if (top == 250u && tn >= 4u) {
                        uint32_t ls[2] = {w[tp + 2], w[tp + 3]};
                        for (int s = 0; s < 2; s++) {
                            if (ls[s] >= bound || !lbl_blk[ls[s]]) { safe = 0; break; }
                            uint32_t sb = lbl_blk[ls[s]] - 1u;
                            if (sb != merge_b && !in_else[sb]) { in_else[sb] = 1; bfs_q[qt++] = sb; }
                        }
                    } else {
                        safe = 0;
                    }
                }
            }
            if (!safe) continue;

            if (npatch && patches[npatch - 1].insert_at == insert_at) continue;
            patches[npatch++] = (patch_t){insert_at, rewrite_inst, rewrite_op_idx, cond_pos, den_ptr};
        }

        // Clear per-function mappings before next function.
        for (uint32_t k = f + 1u; k < fe; k++) {
            uint32_t p = offs[k], op = w[p] & 0xffffu, n = w[p] >> 16;
            if (op == 248u && n >= 2u && w[p + 1] < bound) { lbl_inst[w[p + 1]] = 0; lbl_blk[w[p + 1]] = 0; }
            else if (op == 59u && n >= 4u && w[p + 2] < bound) { tag[w[p + 2]] &= ~112u; fn_base[w[p + 2]] = 0; }
            else if ((op == 65u || op == 66u || op == 67u || op == 83u) && n >= 4u && w[p + 2] < bound) { fn_base[w[p + 2]] = 0; }
        }
        free(blk_start); free(blk_end); free(inst_blk); free(bvis);
        free(in_then); free(in_else); free(blk_stores_den); free(bfs_q);
        f = fe + 1u;
    }

    free(lbl_inst); free(lbl_blk); free(tag); free(def_at); free(fn_base);
    free(taint); free(read_out); free(then_wr);
    if (!npatch) { free(offs); return NULL; }

    uint32_t need_consts = (!cmin ? 4u : 0u) + (!cnmin ? 4u : 0u);
    size_t cap = (size_t)nw + need_consts + (size_t)npatch * 24u + 16u;
    uint32_t *out = malloc(cap * 4u);
    if (!out) { free(offs); return NULL; }

    size_t o = 0;
    for (uint32_t k = 0; k < 5u; k++) out[o++] = w[k];
    uint32_t id = bound;
    int pidx = 0;
    uint32_t active_g = 0, active_rw_inst = 0, active_rw_op = 0;

    for (uint32_t k = 0; k < ni; k++) {
        if (k == fn) {
            if (!cmin)  { cmin  = id++; out[o++] = (4u << 16) | 43u; out[o++] = f32; out[o++] = cmin;  out[o++] = 0x00800000u; }
            if (!cnmin) { cnmin = id++; out[o++] = (4u << 16) | 43u; out[o++] = f32; out[o++] = cnmin; out[o++] = 0x80800000u; }
        }
        while (pidx < npatch && patches[pidx].insert_at == k) {
            patch_t pt = patches[pidx++];
            uint32_t wld = id++, gt = id++, lt = id++, nz = id++, g = id++;
            out[o++] = (4u << 16) | 61u;  out[o++] = f32; out[o++] = wld; out[o++] = pt.den_ptr;
            out[o++] = (5u << 16) | 186u; out[o++] = bt;  out[o++] = gt;  out[o++] = wld; out[o++] = cmin;   // OpFOrdGreaterThan
            out[o++] = (5u << 16) | 184u; out[o++] = bt;  out[o++] = lt;  out[o++] = wld; out[o++] = cnmin;  // OpFOrdLessThan
            out[o++] = (5u << 16) | 166u; out[o++] = bt;  out[o++] = nz;  out[o++] = gt;  out[o++] = lt;     // OpLogicalOr
            out[o++] = (5u << 16) | 167u; out[o++] = bt;  out[o++] = g;   out[o++] = pt.cond_id; out[o++] = nz;   // OpLogicalAnd
            active_g = g; active_rw_inst = pt.rewrite_inst; active_rw_op = pt.rewrite_op_idx;
        }
        uint32_t p = offs[k], n = w[p] >> 16;
        size_t inst_out = o;
        for (uint32_t j = 0; j < n; j++) out[o++] = w[p + j];
        if (active_g && k == active_rw_inst) {
            out[inst_out + active_rw_op] = active_g;
            active_g = 0;
        }
    }

    out[3] = id;
    free(offs);
    if (onw) *onw = (uint32_t)o;
    return out;
}
