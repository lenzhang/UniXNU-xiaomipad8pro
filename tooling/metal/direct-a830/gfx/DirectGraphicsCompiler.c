/* SPDX-License-Identifier: MIT */
#include "DirectGraphicsCompiler.h"
#include "DirectGraphicsXRNir.h"
#include "DirectTextureClampNir.h"
#include "../render/DirectBrspAblation.h"

#include "compiler/glsl_types.h"
#include "compiler/spirv/nir_spirv.h"
#include "freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"
#include "nir_builder.h"
#include "util/ralloc.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local uint32_t g_gfx_compile_ablate_mask = PIANO_BRSP_ABLATE_NONE;
static pthread_rwlock_t g_gfx_ir3_compile_rwlock = PTHREAD_RWLOCK_INITIALIZER;

uint32_t
gfx_set_compile_ablate_mask(uint32_t mask)
{
    const uint32_t previous = g_gfx_compile_ablate_mask;
    g_gfx_compile_ablate_mask = mask & PIANO_BRSP_ABLATE_COMPILE_MASK;
    return previous;
}

uint32_t
gfx_get_compile_ablate_mask(void)
{
    return g_gfx_compile_ablate_mask;
}

void
gfx_ir3_compile_rdlock(void)
{
    pthread_rwlock_rdlock(&g_gfx_ir3_compile_rwlock);
}

void
gfx_ir3_compile_rdunlock(void)
{
    pthread_rwlock_unlock(&g_gfx_ir3_compile_rwlock);
}

struct ir3_compiler *
gfx_ir3_compiler_create(const struct fd_dev_id *id, const struct fd_dev_info *info,
                       const struct ir3_compiler_options *options)
{
    gfx_ir3_compile_rdlock();
    struct ir3_compiler *compiler = ir3_compiler_create(NULL, id, info, options);
    gfx_ir3_compile_rdunlock();
    return compiler;
}

struct gfx_native_stage {
    struct ir3_shader *shader;
    struct ir3_shader_variant *variant;
    struct ir3_driver_ubo data;
};

struct gfx_native {
    struct fd_dev_id id;
    struct fd_dev_info info;
    struct ir3_compiler *compiler;
    struct gfx_native_stage stages[GFX_STAGE_COUNT];
};

/* A post-tessellation vertex function is the evaluation stage. */
static mesa_shader_stage
mesa_stage(enum gfx_stage stage, const struct gfx_air_stage *air)
{
    switch (stage) {
    case GFX_FRAGMENT: return MESA_SHADER_FRAGMENT;
    case GFX_HULL: return MESA_SHADER_TESS_CTRL;
    case GFX_VERTEX: return air->patch_type ? MESA_SHADER_TESS_EVAL : MESA_SHADER_VERTEX;
    default: return MESA_SHADER_VERTEX;
    }
}

struct lowering {
    const struct gfx_air_stage *air;
    struct ir3_driver_ubo *data;
    unsigned heap_set;
    uint64_t xr;
    bool atomic64;
    bool unsupported;
};

static const struct gfx_air_resource *
find_resource(const struct gfx_air_stage *air, unsigned set, unsigned binding)
{
    for (size_t i = 0; i < air->resource_count; ++i) {
        const struct gfx_air_resource *resource = &air->resources[i];
        if (resource->set == set && resource->binding == binding)
            return resource;
    }
    return NULL;
}

static bool
lower_resource(nir_builder *b, nir_intrinsic_instr *intr, void *state)
{
    struct lowering *lower = state;
    switch (intr->intrinsic) {
    case nir_intrinsic_vulkan_resource_index: {
        const struct gfx_air_resource *resource = find_resource(
            lower->air, nir_intrinsic_desc_set(intr), nir_intrinsic_binding(intr));
        nir_scalar index = nir_scalar_resolved(intr->src[0].ssa, 0);
        if (!resource || !nir_scalar_is_const(index) || nir_scalar_as_uint(index) ||
            (resource->kind != GFX_BUFFER && resource->kind != GFX_BLOB &&
             resource->kind != GFX_ARGUMENTS && resource->kind != GFX_IMAGE_IDS &&
             resource->kind != GFX_SAMPLER_IDS)) {
            lower->unsupported = true;
            return false;
        }
        unsigned slot = resource->kind == GFX_BUFFER ? resource->buffer :
                        resource->kind == GFX_BLOB ? GFX_BLOB_SLOT :
                        resource->kind == GFX_ARGUMENTS ? GFX_ARGUMENT_SLOT :
                        GFX_ID_SLOT + (resource->kind == GFX_SAMPLER_IDS);
        b->cursor = nir_before_instr(&intr->instr);
        nir_def_replace(&intr->def, nir_imm_ivec3(b, slot, 0, 0));
        return true;
    }
    case nir_intrinsic_load_vulkan_descriptor:
        nir_def_replace(&intr->def, intr->src[0].ssa);
        return true;
    case nir_intrinsic_vulkan_resource_reindex:
        lower->unsupported = true;
        return false;
    default:
        return false;
    }
}

static bool
lower_data(nir_builder *b, nir_intrinsic_instr *intr, void *state)
{
    struct lowering *lower = state;
    if (intr->intrinsic == nir_intrinsic_load_base_instance ||
        intr->intrinsic == nir_intrinsic_load_base_vertex ||
        intr->intrinsic == nir_intrinsic_load_first_vertex) {
        b->cursor = nir_before_instr(&intr->instr);
        unsigned word = GFX_DRAW_START + (intr->intrinsic == nir_intrinsic_load_base_instance);
        nir_def_replace(&intr->def, ir3_load_driver_ubo(b, 1, lower->data, word));
        return true;
    }
    if (lower->air->amplification > 1 && intr->intrinsic == nir_intrinsic_load_view_index) {
        /* Metal's [[amplification_id]] (Vulkan ViewIndex). Direct draws each amplification as a
         * draw of its own, so the id is a word of the draw, in either stage; no hardware view. */
        b->cursor = nir_before_instr(&intr->instr);
        nir_def_replace(&intr->def, ir3_load_driver_ubo(b, 1, lower->data, GFX_AMP_INDEX));
        return true;
    }
    const bool push = intr->intrinsic == nir_intrinsic_load_push_constant;
    const bool store = intr->intrinsic == nir_intrinsic_store_ssbo;
    const bool query = intr->intrinsic == nir_intrinsic_get_ssbo_size;
    const bool swap = intr->intrinsic == nir_intrinsic_ssbo_atomic_swap;
    const bool atomic = swap || intr->intrinsic == nir_intrinsic_ssbo_atomic;
    const nir_atomic_op op = atomic ? nir_intrinsic_atomic_op(intr) : nir_atomic_op_iadd;
    if (atomic) {
        /* Turnip offers vertexPipelineStoresAndAtomics and fragmentStoresAndAtomics (tu_device.cc)
         * and ir3 emits global atomics in every stage: the compute path's operations and widths
         * (compiler.c lower_storage), bounds-checked like a store. */
        const unsigned bits = intr->def.bit_size;
        const bool valid_op = op == nir_atomic_op_iadd || op == nir_atomic_op_imin ||
                              op == nir_atomic_op_umin || op == nir_atomic_op_imax ||
                              op == nir_atomic_op_umax || op == nir_atomic_op_iand ||
                              op == nir_atomic_op_ior || op == nir_atomic_op_ixor ||
                              op == nir_atomic_op_xchg || op == nir_atomic_op_cmpxchg;
        if (!valid_op || (bits != 32 && (bits != 64 || !lower->atomic64 ||
                                         op == nir_atomic_op_imin || op == nir_atomic_op_imax))) {
            lower->unsupported = true;
            return false;
        }
    }
    if (!push && !store && !query && !atomic && intr->intrinsic != nir_intrinsic_load_ssbo &&
        intr->intrinsic != nir_intrinsic_load_ubo)
        return false;

    b->cursor = nir_before_instr(&intr->instr);
    unsigned slot = GFX_ARGUMENT_SLOT;
    if (!push) {
        nir_scalar index = nir_scalar_resolved(intr->src[store ? 1 : 0].ssa, 0);
        if (!nir_scalar_is_const(index) || nir_scalar_as_uint(index) > slot) {
            lower->unsupported = true;
            return false;
        }
        slot = nir_scalar_as_uint(index);
    }

    if (slot == GFX_ARGUMENT_SLOT) {
        const bool address = intr->def.bit_size == 64 && intr->def.num_components == 1;
        if (store || query || atomic || (!address && intr->def.bit_size != 32)) {
            lower->unsupported = true;
            return false;
        }
        nir_scalar offset = nir_scalar_resolved(intr->src[push ? 0 : 1].ssa, 0);
        if (!nir_scalar_is_const(offset)) {
            lower->unsupported = true;
            return false;
        }
        uint64_t byte = nir_scalar_as_uint(offset) + (push ? nir_intrinsic_base(intr) : 0);
        if (push && byte < lower->air->push_base) {
            lower->unsupported = true;
            return false;
        }
        byte -= push ? lower->air->push_base : 0;
        const unsigned max_dwords = push ? GFX_PUSH_DWORDS : GFX_MAX_UBO_DWORDS - GFX_ARGUMENT_START;
        unsigned components = address ? 2 : intr->def.num_components;
        if (byte % 4 || byte > 4u * (max_dwords - components)) {
            lower->unsupported = true;
            return false;
        }
        unsigned dword = (push ? GFX_PUSH_START : GFX_ARGUMENT_START) + byte / 4;
        nir_def *words = ir3_load_driver_ubo(b, components, lower->data, dword);
        nir_def_replace(&intr->def, address ? nir_pack_64_2x32(b, words) : words);
        return true;
    }

    if ((store || atomic) && (slot >= GFX_BLOB_SLOT || !(lower->air->writes & (1u << slot)))) {
        lower->unsupported = true;
        return false;
    }

    /* Each record is { IOVA.lo, IOVA.hi, bytes, 0 }. Check the whole
     * transaction before forming a global address. Out-of-range loads are
     * zero, and out-of-range stores have no effect. */
    nir_def *record = ir3_load_driver_ubo(b, 4, lower->data, slot * 4);
    nir_def *size = nir_channel(b, record, 2);
    if (query) {
        nir_def_replace(&intr->def, size);
        return true;
    }
    nir_def *value = store ? intr->src[0].ssa : &intr->def;
    unsigned width = value->num_components * MAX2(value->bit_size, 8) / 8;
    nir_def *raw_offset = intr->src[store ? 2 : 1].ssa;
    unsigned shift = store || atomic || intr->intrinsic == nir_intrinsic_load_ssbo ?
                     nir_intrinsic_offset_shift(intr) : 0;
    nir_def *offset = nir_ishl_imm(b, raw_offset, shift);
    nir_def *valid = nir_iand(b, nir_uge_imm(b, size, width),
                             nir_uge(b, nir_iadd_imm(b, size, -(int)width), offset));
    if (shift)
        valid = nir_iand(b, valid, nir_ule_imm(b, raw_offset, UINT32_MAX >> shift));

    /* An atomic carries no alignment; the hardware needs its natural one. */
    const unsigned align_mul = atomic ? width : nir_intrinsic_align_mul(intr);
    const unsigned align_offset = atomic ? 0 : nir_intrinsic_align_offset(intr);
    if (align_mul > 1) {
        nir_def *low = nir_iadd(b, nir_channel(b, record, 0), offset);
        nir_def *remainder = nir_iand_imm(b, low, align_mul - 1);
        valid = nir_iand(b, valid, nir_ieq_imm(b, remainder, align_offset));
    }
    nir_def *base = nir_pack_64_2x32(b, nir_trim_vector(b, record, 2));
    nir_push_if(b, valid);
    nir_def *address = nir_iadd(b, base, nir_u2u64(b, offset));
    if (store) {
        nir_store_global(b, value, address, .align_mul = align_mul, .align_offset = align_offset,
                         .write_mask = nir_intrinsic_write_mask(intr),
                         .access = nir_intrinsic_access(intr));
        nir_pop_if(b, NULL);
        nir_instr_remove(&intr->instr);
    } else {
        nir_def *load = swap ? nir_global_atomic_swap(b, value->bit_size, address, intr->src[2].ssa,
                                                      intr->src[3].ssa, .atomic_op = op)
                      : atomic ? nir_global_atomic(b, value->bit_size, address, intr->src[2].ssa, .atomic_op = op)
                      : nir_load_global(b, value->num_components, value->bit_size, address,
                                        .align_mul = align_mul, .align_offset = align_offset,
                                        .access = nir_intrinsic_access(intr) & ~ACCESS_CAN_SPECULATE);
        nir_push_else(b, NULL);
        nir_def *zero = nir_imm_zero(b, value->num_components, value->bit_size);
        nir_pop_if(b, NULL);
        nir_def_replace(&intr->def, nir_if_phi(b, load, zero));
    }
    return true;
}

/* The stage's view-class row holds linear-view bits followed by ASTC LDR/sRGB clamp bits. A heap
 * index past either set reads its last word, never memory past the row. */
static nir_def *
view_class_bit(nir_builder *b, struct lowering *lower, nir_def *texture, bool clamp)
{
    nir_def *record = ir3_load_driver_ubo(b, 4, lower->data, GFX_LINEAR_SLOT * 4);
    nir_def *words = nir_ushr_imm(b, nir_channel(b, record, 2), 3);
    nir_def *last = nir_iadd_imm(b, words, -1);
    nir_def *word = nir_umin(b, nir_ushr_imm(b, texture, 5), last);
    if (clamp)
        word = nir_iadd(b, word, words);
    nir_def *address = nir_iadd(b, nir_pack_64_2x32(b, nir_trim_vector(b, record, 2)),
                                nir_u2u64(b, nir_ishl_imm(b, word, 2)));
    nir_def *bits = nir_load_global(b, 1, 32, address, .align_mul = 4,
                                    .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER);
    return nir_iand_imm(b, nir_ushr(b, bits, nir_iand_imm(b, texture, 31)), 1);
}

static bool
lower_texture(nir_builder *b, nir_instr *instr, void *state)
{
    if (instr->type != nir_instr_type_tex)
        return false;
    struct lowering *lower = state;
    nir_tex_instr *tex = nir_instr_as_tex(instr);
    bool found = false;
    enum gfx_xr_class xr = GFX_XR_NONE;
    nir_def *texture_slot = NULL, *sampler_slot = NULL;
    int sampler_src = -1;
    bool twin = false;
    b->cursor = nir_before_instr(instr);
    for (unsigned i = 0; i < tex->num_srcs; ++i) {
        const nir_tex_src_type type = tex->src[i].src_type;
        if (type != nir_tex_src_texture_deref && type != nir_tex_src_sampler_deref)
            continue;
        const bool sampler = type == nir_tex_src_sampler_deref;
        nir_deref_instr *deref = nir_src_as_deref(tex->src[i].src);
        const struct gfx_air_resource *resource = NULL;
        const bool indexed = deref && deref->deref_type == nir_deref_type_array;
        nir_deref_instr *root = indexed ? nir_deref_instr_parent(deref) : deref;
        if (root && root->deref_type == nir_deref_type_var)
            resource = find_resource(lower->air, root->var->data.descriptor_set, root->var->data.binding);
        if (!sampler && !indexed && resource && resource->kind == GFX_INPUT_ATTACHMENT &&
            resource->texture < GFX_COLOR_SLOTS &&
            (tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS || tex->sampler_dim == GLSL_SAMPLER_DIM_SUBPASS_MS)) {
            /* Turnip places subpass reads in the non-bindless FS texture table. */
            nir_src_rewrite(&tex->src[i].src, nir_imm_int(b, resource->texture));
            tex->src[i].src_type = nir_tex_src_texture_offset;
            BITSET_SET(b->shader->info.textures_used, resource->texture);
            found = true;
            continue;
        }
        const unsigned expected = indexed ? (sampler ? GFX_SAMPLER_HEAP : GFX_IMAGE_HEAP) :
                                            (sampler ? GFX_SAMPLER : GFX_TEXTURE);
        if (!resource || (resource->kind != expected && (indexed || resource->kind != GFX_COMBINED))) {
            lower->unsupported = true;
            continue;
        }
        if (!sampler && resource->texture < GFX_TEXTURE_SLOTS)
            xr = (enum gfx_xr_class)(((lower->xr >> (2 * resource->texture)) & 3) |
                                     (((lower->xr >> (32 + resource->texture)) & 1) << 2));
        unsigned slot = resource->heap_index + (sampler && resource->kind == GFX_COMBINED);
        nir_def *element = nir_imm_int(b, slot);
        if (indexed) {
            const unsigned stride = gfx_heap_stride(lower->air->resources, lower->air->resource_count);
            element = nir_iadd(b, element, nir_imul_imm(b, nir_u2u32(b, deref->arr.index.ssa), stride));
        }
        if (sampler) {
            /* Rewritten below, once the texture it pairs with is known. */
            sampler_slot = element;
            sampler_src = (int)i;
            twin = gfx_linear_twin(resource);
            found = true;
            continue;
        }
        texture_slot = element;
        nir_def *handle = nir_bindless_resource_ir3(b, 32, element, .desc_set = lower->heap_set);
        nir_src_rewrite(&tex->src[i].src, handle);
        tex->src[i].src_type = nir_tex_src_texture_handle;
        found = true;
    }
    if (sampler_src >= 0) {
        /* A twinned sampler is decided per sampled pair: its linear twin where this texture's
         * view does not take the cubic filter. */
        if (twin && texture_slot)
            sampler_slot = nir_iadd(b, sampler_slot, view_class_bit(b, lower, texture_slot, false));
        nir_def *handle = nir_bindless_resource_ir3(b, 32, sampler_slot, .desc_set = lower->heap_set);
        nir_src_rewrite(&tex->src[sampler_src].src, handle);
        tex->src[sampler_src].src_type = nir_tex_src_sampler_handle;
    }
    if (!found)
        lower->unsupported = true;
    if (texture_slot)
        gfx_clamp_unorm_texture(b, tex, view_class_bit(b, lower, texture_slot, true));
    if (xr != GFX_XR_NONE)
        gfx_decode_xr_texture(b, tex, xr);
    return found;
}

static bool
storage_image(const struct gfx_air_resource *resource)
{
    return resource && (resource->kind == GFX_STORAGE_IMAGE || resource->kind == GFX_STORAGE_IMAGE_WRITE);
}

/* A storage texture's load, store and size queries read the slot's storage descriptor in the stage's
 * bindless heap, as the compute compiler's heap images do (compiler.c lower_texture): the handle is the
 * resource's heap entry, and ir3 emits the bindless isam / stib / resinfo from it (Turnip binds every
 * storage image bindlessly the same way). The descriptor's extent bounds the access (Turnip's
 * robustImageAccess, tu_device.cc:578 at ede73731, has no shader-side bounds lowering). A store needs
 * a slot the function writes: the draw orders only those textures as written. Image atomics are not
 * lowered here. */
static bool
lower_image(nir_builder *b, nir_intrinsic_instr *intr, void *state)
{
    struct lowering *lower = state;
    switch (intr->intrinsic) {
    case nir_intrinsic_image_deref_load:
    case nir_intrinsic_image_deref_store:
    case nir_intrinsic_image_deref_size:
    case nir_intrinsic_image_deref_samples:
        break;
    default:
        /* Any other access through an image variable (atomics, sparse loads) stays unlowered. */
        if (!strncmp(nir_intrinsic_infos[intr->intrinsic].name, "image_deref_", strlen("image_deref_")))
            lower->unsupported = true;
        return false;
    }
    nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
    const struct gfx_air_resource *resource = deref && deref->deref_type == nir_deref_type_var ?
        find_resource(lower->air, deref->var->data.descriptor_set, deref->var->data.binding) : NULL;
    if (!storage_image(resource) ||
        (intr->intrinsic == nir_intrinsic_image_deref_store && resource->kind != GFX_STORAGE_IMAGE_WRITE)) {
        lower->unsupported = true;
        return false;
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *handle = nir_bindless_resource_ir3(b, 32, nir_imm_int(b, resource->heap_index),
                                                .desc_set = lower->heap_set);
    nir_rewrite_image_intrinsic(intr, handle, nir_image_intrinsic_type_bindless);
    return true;
}

static bool
valid_variables(const nir_shader *nir, const struct gfx_air_stage *air, bool *input_attachments)
{
    nir_foreach_variable_in_shader(var, nir) {
        switch (var->data.mode) {
        case nir_var_shader_in:
        case nir_var_shader_out:
        case nir_var_system_value:
        case nir_var_shader_temp:
        case nir_var_mem_global:
        case nir_var_mem_constant:
        case nir_var_mem_push_const:
            break;
        case nir_var_image: {
            const struct gfx_air_resource *resource =
                find_resource(air, var->data.descriptor_set, var->data.binding);
            if (!resource || glsl_type_is_array(var->type) ||
                (resource->kind != GFX_INPUT_ATTACHMENT && !storage_image(resource)))
                return false;
            *input_attachments |= resource->kind == GFX_INPUT_ATTACHMENT;
            break;
        }
        case nir_var_uniform: {
            const struct gfx_air_resource *resource =
                find_resource(air, var->data.descriptor_set, var->data.binding);
            if (!resource || glsl_type_is_array(var->type) !=
                (resource->kind == GFX_IMAGE_HEAP || resource->kind == GFX_SAMPLER_HEAP))
                return false;
            break;
        }
        case nir_var_mem_ubo:
        case nir_var_mem_ssbo:
            if (glsl_type_is_array(var->type))
                return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

/* An amplified vertex function's render target slice is its own index plus the amplification's
 * offset (setVertexAmplificationCount:). The draw's word holds the offset in its low half and
 * the pass's last slice index in its high half; both are read once into function temps, and
 * add_layer_offset() then adds the offset to every slice store and keeps the sum inside the
 * pass: a slice at or past the pass's layers would address memory past the attachment. A
 * function that writes no slice stores zero here, so it stores the offset alone (0 in a pass of
 * one layer, as Metal renders slice 0 there). ShaderOutputLayer without amplification has an
 * offset of zero but needs the same bound. Returns the two temps, or none for an ordinary
 * vertex function with no slice output. */
struct amplification_temps {
    nir_variable *offset, *limit;
};

static struct amplification_temps
amplification_slice(nir_shader *nir, struct ir3_driver_ubo *data, bool amplified)
{
    struct amplification_temps temps = {};
    nir_function_impl *impl = nir_shader_get_entrypoint(nir);
    nir_variable *slice = NULL;
    nir_foreach_variable_in_shader(var, nir)
        if (var->data.mode == nir_var_shader_out && var->data.location == VARYING_SLOT_LAYER)
            slice = var;
    if (!slice && !amplified)
        return temps;
    if (!slice) {
        slice = nir_variable_create(nir, nir_var_shader_out, glsl_uint_type(), "amplification_slice");
        slice->data.location = VARYING_SLOT_LAYER;
        slice->data.interpolation = INTERP_MODE_FLAT;
    }
    temps.offset = nir_variable_create(nir, nir_var_function_temp, glsl_uint_type(), "amplification_offset");
    temps.limit = nir_variable_create(nir, nir_var_function_temp, glsl_uint_type(), "amplification_limit");
    nir_builder b = nir_builder_at(nir_before_block(nir_start_block(impl)));
    nir_def *word = ir3_load_driver_ubo(&b, 1, data, GFX_AMP_LAYER);
    nir_store_var(&b, temps.offset, nir_iand_imm(&b, word, 0xffff), 1);
    nir_store_var(&b, temps.limit, nir_ushr_imm(&b, word, 16), 1);
    nir_store_var(&b, slice, nir_imm_zero(&b, 1, 32), 1);
    return temps;
}

static bool
add_layer_offset(nir_builder *b, nir_instr *instr, void *state)
{
    if (instr->type != nir_instr_type_intrinsic)
        return false;
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
    if (intr->intrinsic != nir_intrinsic_store_output ||
        nir_intrinsic_io_semantics(intr).location != VARYING_SLOT_LAYER)
        return false;
    const struct amplification_temps *temps = state;
    b->cursor = nir_before_instr(instr);
    nir_def *sum = nir_iadd(b, intr->src[0].ssa, nir_load_var(b, temps->offset));
    nir_src_rewrite(&intr->src[0], nir_umin(b, sum, nir_load_var(b, temps->limit)));
    return true;
}

/* ir3 exports [[color(0), index(1)]] as output 1, the output of colour attachment 1. A pipeline
 * whose blend cannot read it (gfx_air_stage.second_output is 0) keeps it as a private variable, so
 * attachment 1 gets the function's own [[color(1)]] or keeps its contents, as on Apple's GPUs.
 * Where the blend may read it, a function that leaves it unassigned (Metal makes that pipeline,
 * with an undefined picture) exports zero: NIR would drop the store of an undefined value, and
 * the blender must always get its input. */
static void
place_second_output(nir_shader *nir, bool readable)
{
    bool found = false;
    nir_foreach_variable_with_modes(var, nir, nir_var_shader_out) {
        if (!var->data.index)
            continue;
        found = true;
        if (!readable)
            var->data.mode = nir_var_shader_temp;
    }
    if (found && readable)
        NIR_PASS(_, nir, nir_lower_undef_to_zero, NULL);
    else if (found)
        nir_fixup_deref_modes(nir);
}

static bool
licm_contained_global(nir_instr *instr, nir_loop *loop, bool dominates_exit)
{
    (void)loop;
    (void)dominates_exit;
    if (instr->type == nir_instr_type_alu || instr->type == nir_instr_type_deref)
        return true;
    if (instr->type != nir_instr_type_intrinsic)
        return false;
    nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
    switch (intr->intrinsic) {
    case nir_intrinsic_load_global:
    case nir_intrinsic_load_global_constant:
    case nir_intrinsic_load_global_offset:
    case nir_intrinsic_load_global_constant_offset:
    case nir_intrinsic_load_global_bounded:
    case nir_intrinsic_load_global_constant_bounded:
    case nir_intrinsic_load_global_2x32: {
        const unsigned required = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER;
        return (nir_intrinsic_access(intr) & required) == required;
    }
    default:
        return false;
    }
}

static nir_shader *
import_stage(struct gfx_native *native, enum gfx_stage stage,
             const struct gfx_air_stage *air, uint64_t xr, const char **error)
{
    struct nir_spirv_specialization *spec = NULL;
    if (air->spec_count) {
        spec = vtn_alloc_specialization(air->spec_count);
        if (!spec) {
            *error = "could not allocate SPIR-V specialization";
            return NULL;
        }
        for (size_t i = 0; i < air->spec_count; ++i) {
            if (!vtn_add_specialization_entry(spec, i, air->spec[i].id,
                                               air->spec[i].size, &air->spec[i].value, true)) {
                *error = "invalid graphics SPIR-V specialization";
                vtn_free_specialization(spec);
                return NULL;
            }
        }
    }
    const struct spirv_to_nir_options options = {
        .environment = NIR_SPIRV_VULKAN,
        .ssbo_addr_format = nir_address_format_vec2_index_32bit_offset,
        .ubo_addr_format = nir_address_format_vec2_index_32bit_offset,
        .phys_ssbo_addr_format = nir_address_format_64bit_global,
        .push_const_addr_format = nir_address_format_32bit_offset,
        .min_ssbo_alignment = 4,
        .min_ubo_alignment = 16,
    };
    nir_shader *nir = spirv_to_nir(air->words, air->word_count, spec,
                                  mesa_stage(stage, air),
                                  air->entry, &options, ir3_get_compiler_options(native->compiler));
    if (spec)
        vtn_free_specialization(spec);
    if (!nir) {
        *error = "graphics SPIR-V import failed";
        return NULL;
    }

    NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_function_temp);
    NIR_PASS(_, nir, nir_lower_returns);
    NIR_PASS(_, nir, nir_inline_functions);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_constant_folding);
    NIR_PASS(_, nir, nir_opt_deref);
    nir_remove_non_cmat_call_entrypoints(nir);
    if (stage == GFX_FRAGMENT)
        place_second_output(nir, air->second_output);
    NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_all);
    NIR_PASS(_, nir, nir_lower_global_vars_to_local);
    NIR_PASS(_, nir, nir_split_var_copies);
    NIR_PASS(_, nir, nir_lower_var_copies);
    if (stage == GFX_FRAGMENT && air->force_sample_shading)
        nir->info.fs.uses_sample_shading = true;
    NIR_PASS(_, nir, nir_lower_system_values);
    if (stage == GFX_FRAGMENT) {
        /* ir3 has neither point-coordinate nor fragment primitive-id system values: as in Turnip
         * (tu_shader.cc), both are varyings (DirectGraphicsPipeline.cpp, VARYING_SLOT_PNTC and
         * VARYING_SLOT_PRIMITIVE_ID). Core Animation's generic fixed-function fragment shader
         * reads point_coord; VFX/Weather custom mesh shaders read [[primitive_id]]. */
        const nir_lower_sysvals_to_varyings_options sysvals = {
            .point_coord = true,
            .primitive_id = true,
        };
        NIR_PASS(_, nir, nir_lower_sysvals_to_varyings, &sysvals);
    }
    NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_all,
             &(nir_remove_dead_variables_options){0});
    if (stage == GFX_VERTEX) {
        /* Vulkan's common runtime (vk_nir.c) does this once dead variables are gone: ir3 reads
         * info.clip/cull_distance_array_size and one merged CLIP_DIST0/1 pair, and the VPC
         * link programs PC_VS_CNTL, VPC_VS_CLIP_CULL_CNTL and GRAS_CL_VS_CLIP_CULL_DISTANCE
         * from them (Metal [[clip_distance]] / [[cull_distance]]; Maps' DaVinci shaders). */
        nir_gather_clip_cull_distance_sizes_from_vars(nir);
        NIR_PASS(_, nir, nir_merge_clip_cull_distance_vars);
    }
    bool input_attachments = false;
    if (!valid_variables(nir, air, &input_attachments)) {
        *error = "graphics SPIR-V uses an unsupported memory or resource mode";
        ralloc_free(nir);
        return NULL;
    }
    if (input_attachments) {
        const nir_input_attachment_options attachments = {0};
        NIR_PASS(_, nir, nir_lower_input_attachments, &attachments);
    }

    const nir_opt_access_options access_options = { .is_vulkan = true };
    NIR_PASS(_, nir, nir_opt_access, &access_options);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const, nir_address_format_32bit_offset);
    NIR_PASS(_, nir, nir_convert_address_format, nir_var_mem_global,
             nir_address_format_64bit_global, nir_address_format_64bit_global_32bit_offset);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
             nir_address_format_64bit_global_32bit_offset);
    /* Turnip's tu_lower_nir infers reorderable access before explicit IO. Keep the equivalent
     * CSE/GCM here, before lower_data puts descriptor loads behind bounds-check branches. */
    NIR_PASS(_, nir, nir_opt_cse);
    NIR_PASS(_, nir, nir_opt_gcm, true, false);
    /* This Mesa's GCM keeps non-texture intrinsics in large loops. LICM finishes the read-only
     * table loads; its filter admits pure address work and contained read-only loads only. */
    NIR_PASS(_, nir, nir_opt_licm, licm_contained_global);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo,
             nir_address_format_vec2_index_32bit_offset);
    nir->info.num_ubos = 0;
    struct lowering lower = { .air = air, .data = &native->stages[stage].data, .heap_set = stage, .xr = xr,
                              .atomic64 = native->info.props.has_64b_ssbo_atomics };
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_resource, nir_metadata_none, &lower);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_algebraic);
    NIR_PASS(_, nir, nir_opt_constant_folding);
    const nir_lower_mem_access_bit_sizes_options mem_options = {
        .callback = ir3_mem_access_size_align,
        .modes = nir_var_mem_push_const,
    };
    NIR_PASS(_, nir, nir_lower_mem_access_bit_sizes, &mem_options);
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_data, nir_metadata_none, &lower);
    NIR_PASS(_, nir, nir_shader_instructions_pass, lower_texture, nir_metadata_none, &lower);
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_image, nir_metadata_none, &lower);
    /* Inside the driver UBO's accounting, which ir3_update_driver_ubo closes below. */
    struct amplification_temps layer = {};
    if (stage == GFX_VERTEX)
        layer = amplification_slice(nir, lower.data, air->amplification > 1);
    if (lower.unsupported) {
        *error = "graphics SPIR-V uses a resource access outside the direct binding layout";
        ralloc_free(nir);
        return NULL;
    }
    NIR_PASS(_, nir, nir_opt_dce);
    NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_uniform | nir_var_image | nir_var_mem_ubo | nir_var_mem_ssbo |
             nir_var_mem_push_const, &(nir_remove_dead_variables_options){0});
    nir->info.num_ubos = 0;
    nir->info.num_ssbos = 0;
    nir->info.num_textures = 0;
    if (lower.data->size) {
        /* ir3 reserves slot 0. Restore the count for our driver UBO. */
        nir->info.num_ubos = lower.data->idx + 1;
        ir3_update_driver_ubo(nir, lower.data, "direct_graphics_data");
    }

    ir3_nir_lower_io_vars_to_temporaries(nir);
    nir_assign_io_var_locations(nir, nir_var_shader_in);
    nir_assign_io_var_locations(nir, nir_var_shader_out);
    ir3_nir_lower_io(nir);
    if (layer.offset)
        NIR_PASS(_, nir, nir_shader_instructions_pass, add_layer_offset, nir_metadata_none, &layer);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    return nir;
}

/* The hardware's primitive id behind the tessellator is the word the hull stage stores with the
 * patch's factors. Turnip stores the draw's patch count there (ir3's tcs_store_primid); Metal's
 * [[primitive_id]] is the patch's position, patchStart included, which the translator's vertex stage
 * hands the hull stage in its first output (TessellationStage::PATCH_INDEX_LOCATION). */
static void
store_patch_position(nir_shader *hull)
{
    nir_builder b = nir_builder_at(nir_before_impl(nir_shader_get_entrypoint(hull)));
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *position = nir_load_per_vertex_input(&b, 1, 32, zero, zero, .base = 0,
        .dest_type = nir_type_uint32,
        .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
    nir_store_output(&b, position, zero, .src_type = nir_type_uint32,
        .io_semantics = {.location = VARYING_SLOT_PRIMITIVE_ID, .num_slots = 1});
    nir_shader_gather_info(hull, nir_shader_get_entrypoint(hull));
}

/* The execution modes may stand on either tessellation stage; ir3 and the register state read them
 * from the evaluation stage, and the output vertices from the control stage (Turnip, tu_shader.cc). */
static unsigned
merge_tessellation(nir_shader *hull, nir_shader *domain)
{
    if (domain->info.tess._primitive_mode == TESS_PRIMITIVE_UNSPECIFIED)
        domain->info.tess._primitive_mode = hull->info.tess._primitive_mode;
    domain->info.tess.point_mode |= hull->info.tess.point_mode;
    domain->info.tess.ccw |= hull->info.tess.ccw;
    if (domain->info.tess.spacing == TESS_SPACING_UNSPECIFIED)
        domain->info.tess.spacing = hull->info.tess.spacing;
    if (hull->info.tess.tcs_vertices_out == 0)
        hull->info.tess.tcs_vertices_out = domain->info.tess.tcs_vertices_out;
    switch (domain->info.tess._primitive_mode) {
    case TESS_PRIMITIVE_TRIANGLES: return IR3_TESS_TRIANGLES;
    case TESS_PRIMITIVE_QUADS: return IR3_TESS_QUADS;
    default: return IR3_TESS_NONE;
    }
}

static nir_shader *
create_noop_fs(struct gfx_native *native)
{
    /* Mirror Mesa Turnip's tu_empty_fs_create (tu_shader.cc): compile an empty
     * fragment shader so SP_PS_BASE/SP_PS_CONFIG always name a valid end
     * program while RB/GRAS/SP fs_disable bypasses FS execution. */
    nir_builder b = nir_builder_init_simple_shader(
        MESA_SHADER_FRAGMENT, ir3_get_compiler_options(native->compiler), "noop_fs");
    ir3_nir_lower_io_vars_to_temporaries(b.shader);
    nir_assign_io_var_locations(b.shader, nir_var_shader_in);
    nir_assign_io_var_locations(b.shader, nir_var_shader_out);
    ir3_nir_lower_io(b.shader);
    nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
    return b.shader;
}

static struct gfx_native *
compile_native(const struct gfx_air_stage *const air[GFX_STAGE_COUNT], unsigned stages,
               const uint64_t xr[2], const char **error)
{
    struct gfx_native *native = calloc(1, sizeof(*native));
    if (!native) {
        *error = "graphics compiler allocation failed";
        return NULL;
    }
    const uint32_t ablate = g_gfx_compile_ablate_mask;
    const bool no_early_preamble = (ablate & PIANO_BRSP_ABLATE_A) != 0;
    const bool no_preamble = (ablate & PIANO_BRSP_ABLATE_B) != 0;
    const bool no_mergedregs = (ablate & PIANO_BRSP_ABLATE_F) != 0;

    glsl_type_singleton_init_or_ref();
    native->id.chip_id = 0x44050001;
    native->info = fd_dev_info(&native->id);
    if (no_early_preamble)
        native->info.props.has_early_preamble = false;
    const struct ir3_compiler_options compiler_options = {
        .disable_cache = true,
        .push_ubo_with_preamble = no_preamble ? false : native->info.props.load_shader_consts_via_preamble,
        .bindless_fb_read_descriptor = -1,
        .bindless_fb_read_slot = -1,
        .storage_16bit = native->info.props.storage_16bit,
        .storage_8bit = native->info.props.storage_8bit,
    };
    native->compiler = gfx_ir3_compiler_create(&native->id, &native->info, &compiler_options);
    if (!native->compiler) {
        *error = "ir3 compiler allocation failed";
        glsl_type_singleton_decref();
        free(native);
        return NULL;
    }
    if (no_preamble)
        native->compiler->has_preamble = false;
    if (no_mergedregs)
        native->compiler->mergedregs = false;

    uint32_t saved_debug = 0;
    if (no_preamble) {
        pthread_rwlock_wrlock(&g_gfx_ir3_compile_rwlock);
        saved_debug = ir3_shader_debug;
        ir3_shader_debug = saved_debug | IR3_DBG_NOPREAMBLE | IR3_DBG_NOUBOOPT;
    } else {
        gfx_ir3_compile_rdlock();
    }

    /* The tessellation stages are compiled for one another: import every stage first. */
    nir_shader *imported[GFX_STAGE_COUNT] = {0};
    struct ir3_shader_key shader_key = {0};
    for (unsigned i = 0; i < GFX_STAGE_COUNT; ++i) {
        native->stages[i].data.idx = -1;
        if (!(stages & BITFIELD_BIT(i)))
            continue;
        if (i == GFX_FRAGMENT && !air[i]) {
            imported[i] = create_noop_fs(native);
        } else if (!air[i]) {
            *error = "missing graphics shader stage input";
            goto fail;
        } else {
            imported[i] = import_stage(native, i, air[i], i < 2 ? xr[i] : 0, error);
        }
        if (!imported[i])
            goto fail;
    }
    if (stages & BITFIELD_BIT(GFX_HULL)) {
        shader_key.tessellation = merge_tessellation(imported[GFX_HULL], imported[GFX_VERTEX]);
        if (shader_key.tessellation == IR3_TESS_NONE || imported[GFX_HULL]->info.tess.tcs_vertices_out != 1) {
            *error = "the patch stages state no triangle or quad domain";
            goto fail;
        }
        if (imported[GFX_FRAGMENT]->info.inputs_read & VARYING_BIT_PRIMITIVE_ID)
            store_patch_position(imported[GFX_HULL]);
    }
    const bool binning_stage = !(stages & BITFIELD_BIT(GFX_HULL));
    for (unsigned i = 0; i < GFX_STAGE_COUNT; ++i) {
        if (!(stages & BITFIELD_BIT(i)))
            continue;
        struct gfx_native_stage *target = &native->stages[i];
        const enum ir3_wavesize_option waves = i == GFX_FRAGMENT &&
            native->info.props.supports_double_threadsize ? IR3_SINGLE_OR_DOUBLE : IR3_SINGLE_ONLY;
        const struct ir3_shader_options options = {
            .api_wavesize = waves,
            .real_wavesize = waves,
        };
        ir3_finalize_nir(native->compiler, &options.nir_options, imported[i]);
        target->shader = ir3_shader_from_nir(native->compiler, imported[i], &options);
        imported[i] = NULL;
        target->variant = ir3_shader_create_variant(target->shader, &shader_key, false);
        if (!target->variant || (i == GFX_VERTEX && binning_stage && !target->variant->binning)) {
            *error = i == GFX_FRAGMENT ? "Gen8 fragment compilation failed" :
                     binning_stage ? "Gen8 vertex or binning compilation failed" :
                                     "Gen8 tessellation stage compilation failed";
            goto fail;
        }
    }
    const struct ir3_shader_variant *variants[MESA_SHADER_STAGES] = {0};
    for (unsigned i = 0; i < GFX_STAGE_COUNT; ++i)
        if (native->stages[i].variant)
            variants[native->stages[i].variant->type] = native->stages[i].variant;
    uint32_t trim = ir3_trim_constlen(variants, native->compiler);
    shader_key.safe_constlen = true;
    for (unsigned i = 0; i < GFX_STAGE_COUNT; ++i) {
        struct gfx_native_stage *stage = &native->stages[i];
        if (!stage->variant || !(trim & BITFIELD_BIT(stage->variant->type)))
            continue;
        ralloc_free(stage->variant);
        stage->variant = ir3_shader_create_variant(stage->shader, &shader_key, false);
        if (!stage->variant || (i == GFX_VERTEX && binning_stage && !stage->variant->binning)) {
            *error = "ir3 could not fit the pipeline's combined constant budget";
            goto fail;
        }
    }
    if (no_preamble)
        ir3_shader_debug = saved_debug;
    pthread_rwlock_unlock(&g_gfx_ir3_compile_rwlock);
    return native;

fail:
    for (unsigned i = 0; i < GFX_STAGE_COUNT; ++i)
        ralloc_free(imported[i]);
    if (no_preamble)
        ir3_shader_debug = saved_debug;
    pthread_rwlock_unlock(&g_gfx_ir3_compile_rwlock);
    gfx_free_native(native);
    return NULL;
}

struct gfx_native *
gfx_compile_native(const struct gfx_air_stage *const air[GFX_STAGE_COUNT],
                   const uint64_t xr[2], const char **error)
{
    unsigned stages = BITFIELD_BIT(GFX_VERTEX) | BITFIELD_BIT(GFX_FRAGMENT);
    if (air[GFX_VERTEX] && air[GFX_VERTEX]->patch_type)
        stages |= BITFIELD_BIT(GFX_PATCH_VERTEX) | BITFIELD_BIT(GFX_HULL);
    return compile_native(air, stages, xr, error);
}

struct gfx_native *
gfx_compile_native_stage(enum gfx_stage stage, const struct gfx_air_stage *input,
                         const char **error)
{
    const struct gfx_air_stage *air[GFX_STAGE_COUNT] = {0};
    const uint64_t xr[2] = {0, 0};
    air[stage] = input;
    return compile_native(air, BITFIELD_BIT(stage), xr, error);
}

void
gfx_free_native(struct gfx_native *native)
{
    if (!native)
        return;
    for (unsigned i = 0; i < ARRAY_SIZE(native->stages); ++i) {
        struct gfx_native_stage *stage = &native->stages[i];
        ralloc_free(stage->variant);
        if (stage->shader) {
            ir3_shader_destroy(stage->shader);
        }
    }
    ir3_compiler_destroy(native->compiler);
    glsl_type_singleton_decref();
    free(native);
}

const struct fd_dev_info *gfx_device(const struct gfx_native *native) { return &native->info; }

size_t
gfx_native_bytes(const struct gfx_native *native)
{
    size_t bytes = sizeof(*native) + sizeof(*native->compiler);
    for (unsigned i = 0; i < ARRAY_SIZE(native->stages); ++i) {
        const struct gfx_native_stage *stage = &native->stages[i];
        if (stage->shader)
            bytes += sizeof(*stage->shader) + sizeof(*stage->shader->nir);
        if (stage->variant) {
            bytes += sizeof(*stage->variant) + stage->variant->info.size;
            const struct ir3_shader_variant *bin = stage->variant->binning;
            if (bin)
                bytes += sizeof(*bin) + bin->info.size;
        }
    }
    return bytes;
}

const struct ir3_shader_variant *
gfx_vertex(const struct gfx_native *native, int binning)
{
    const struct ir3_shader_variant *vs = native->stages[GFX_VERTEX].variant;
    return binning ? vs->binning : vs;
}

const struct ir3_shader_variant *gfx_fragment(const struct gfx_native *native)
{
    return native->stages[GFX_FRAGMENT].variant;
}

const struct ir3_shader_variant *gfx_patch_stage(const struct gfx_native *native, enum gfx_stage stage)
{
    return native->stages[stage].variant;
}

int gfx_data_slot(const struct gfx_native *native, enum gfx_stage stage)
{
    return native->stages[stage].data.idx;
}

uint32_t gfx_data_words(const struct gfx_native *native, enum gfx_stage stage)
{
    return native->stages[stage].data.size;
}
