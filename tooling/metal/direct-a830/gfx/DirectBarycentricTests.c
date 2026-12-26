/* SPDX-License-Identifier: MIT */
/* [[barycentric_coord]] through the pipeline's own route (translator, then this compiler). The two stages ir3
 * receives are evaluated here: the vertex stage for each vertex index of a triangle, the fragment stage for each
 * corner the rasterizer may start from, with the vertex stage's own numbers at the corners. What the fragment
 * returns must be the weights of the vertices in the draw's order. */
#include "nir.h"
#include "ir3/ir3_shader.h"

static nir_shader *received[MESA_SHADER_STAGES];

static struct ir3_shader *
capture(struct ir3_compiler *ir3, nir_shader *nir, const struct ir3_shader_options *options)
{
    if (!received[nir->info.stage])   /* the build as written; a reordered one comes second */
        received[nir->info.stage] = nir_shader_clone(NULL, nir);
    return ir3_shader_from_nir(ir3, nir, options);
}
#define ir3_shader_from_nir capture
#include "gfx/DirectGraphicsCompiler.c"
#undef ir3_shader_from_nir

#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #test); exit(1); } } while (0)

static struct gfx_native *native;
static const char *refusal;

static int
consume(void *context, const struct gfx_air_stage *const *stages)
{
    (void)context;
    const struct gfx_texture_classes classes[2] = {0};
    refusal = NULL;
    native = gfx_compile_native(stages, classes, &refusal);
    return native ? 0 : -1;
}

static uint8_t *library;
static size_t length;

static bool
compile(const char *vertex, const char *fragment)
{
    static char error[2048];
    static struct gfx_air_tessellation patches;   /* GraphicsFixtures.metal, PatchIn */
    patches.max_factor = 16;
    patches.layout.attributes[0].format = 30;
    patches.layout.attributes[0].buffer = 1;
    patches.layout.attributes[1].format = 29;
    patches.layout.attributes[1].offset = 12;
    patches.layout.attributes[1].buffer = 1;
    patches.layout.attributes[2].format = 31;
    patches.layout.attributes[2].buffer = 2;
    patches.layout.buffers[1].stride = 20;
    patches.layout.buffers[1].step_function = 4;
    patches.layout.buffers[1].step_rate = 1;
    patches.layout.buffers[2].stride = 16;
    patches.layout.buffers[2].step_function = 3;
    patches.layout.buffers[2].step_rate = 1;
    const struct gfx_air_options options = {.samples = 1, .color_formats = {125}, .amplification_max = 1, .amplification_count = 1,
                                            .tessellation = &patches};
    for (unsigned i = 0; i < MESA_SHADER_STAGES; ++i) {
        ralloc_free(received[i]);
        received[i] = NULL;
    }
    native = NULL;
    refusal = NULL;
    const int failed = gfx_translate_air(library, length, library, length, vertex, fragment, &options, consume, NULL,
                                         error, sizeof(error));
    if (failed && !refusal)
        refusal = error;
    return !failed;
}

/* What the evaluated stage sees. */
struct scene {
    uint32_t vertex_id;
    float place[3];                         /* in the patch */
    float ij[2], number[3][2], attribute;   /* number[k]: at the rasterizer's corner k */
    float first[2];
    unsigned flat, corners;
    unsigned linear, smooth;                /* counts of the weights asked for */
};

static bool
supply(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
    struct scene *scene = data;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *value = NULL;
    switch (intr->intrinsic) {
    case nir_intrinsic_load_vertex_id:
        value = nir_imm_int(b, scene->vertex_id);
        break;
    case nir_intrinsic_load_tess_coord:
    case nir_intrinsic_load_tess_coord_xy:
        value = nir_trim_vector(b, nir_imm_vec3(b, scene->place[0], scene->place[1], scene->place[2]), intr->def.num_components);
        break;
    case nir_intrinsic_load_barycentric_pixel:
        *(nir_intrinsic_interp_mode(intr) == INTERP_MODE_NOPERSPECTIVE ? &scene->linear : &scene->smooth) += 1;
        value = nir_imm_vec2(b, scene->ij[0], scene->ij[1]);
        break;
    case nir_intrinsic_load_input:
    case nir_intrinsic_load_interpolated_input: {
        const unsigned slot = nir_intrinsic_io_semantics(intr).location;
        float at[2] = {scene->attribute, scene->attribute};
        if (slot == scene->flat && intr->intrinsic == nir_intrinsic_load_input) {
            memcpy(at, scene->first, sizeof(at));
        } else if (slot == scene->corners && intr->intrinsic == nir_intrinsic_load_interpolated_input) {
            CHECK(nir_src_is_const(intr->src[0]));
            const float i = nir_src_comp_as_float(intr->src[0], 0), j = nir_src_comp_as_float(intr->src[0], 1);
            for (unsigned c = 0; c < 2; ++c)
                at[c] = scene->number[0][c] + i * (scene->number[1][c] - scene->number[0][c]) +
                        j * (scene->number[2][c] - scene->number[0][c]);
        }
        nir_def *parts[4];
        for (unsigned c = 0; c < intr->def.num_components; ++c)
            parts[c] = nir_imm_float(b, at[(nir_intrinsic_component(intr) + c) & 1]);
        value = nir_vec(b, parts, intr->def.num_components);
        break;
    }
    default: return false;
    }
    nir_def_replace(&intr->def, value);
    return true;
}

/* The constants the stage stores to `slot`; false if it stores none. */
static bool
evaluate(mesa_shader_stage stage, struct scene *scene, unsigned slot, float out[4])
{
    nir_shader *nir = nir_shader_clone(NULL, received[stage]);
    nir_shader_intrinsics_pass(nir, supply, nir_metadata_none, scene);
    bool progress = true;
    while (progress) {
        progress = false;
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
        NIR_PASS(progress, nir, nir_opt_algebraic);
        NIR_PASS(progress, nir, nir_opt_dce);
    }
    bool found = false;
    nir_foreach_block(block, nir_shader_get_entrypoint(nir))
        nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_store_output || nir_intrinsic_io_semantics(intr).location != slot)
                continue;
            for (unsigned c = 0; c < intr->src[0].ssa->num_components; ++c) {
                nir_scalar channel = nir_scalar_resolved(intr->src[0].ssa, c);
                CHECK(nir_scalar_is_const(channel));
                out[nir_intrinsic_component(intr) + c] = nir_scalar_as_float(channel);
            }
            found = true;
        }
    ralloc_free(nir);
    return found;
}

static void
weights(const char *fragment, bool linear)
{
    CHECK(compile("weights_vs", fragment));
    const struct ir3_shader_variant *fs = gfx_fragment(native), *vs = gfx_vertex(native, 0), *binning = gfx_vertex(native, 1);
    struct scene scene = {.flat = VARYING_SLOT_VAR30, .corners = VARYING_SLOT_VAR31, .attribute = 0.375f};
    unsigned seen = 0;
    for (unsigned i = 0; i < fs->inputs_count; ++i) {
        if (fs->inputs[i].sysval)
            continue;
        if (fs->inputs[i].slot == scene.flat && fs->inputs[i].compmask)
            seen += fs->inputs[i].flat && fs->inputs[i].compmask == 3;
        if (fs->inputs[i].slot == scene.corners && fs->inputs[i].compmask)
            seen += !fs->inputs[i].flat && fs->inputs[i].compmask == 3;
    }
    CHECK(seen == 2);   /* the interpolator keeps them apart */
    CHECK(ir3_find_output(vs, scene.flat) >= 0 && ir3_find_output(vs, scene.corners) >= 0);
    CHECK(ir3_find_output(binning, scene.flat) < 0 && ir3_find_output(binning, scene.corners) < 0);

    static const uint32_t triangles[][3] = {{0, 1, 2}, {2, 1, 0}, {65535, 65536, 65537}, {7, 65543, 131079},
                                            {0xfffffffd, 0xfffffffe, 0xffffffff}, {0, 0xffff0000, 0xffff}, {40000, 3, 40001}};
    static const float at[][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {.5f, .25f, .25f}, {.125f, .25f, .625f}, {.6f, .3f, .1f}};
    unsigned checked = 0;
    for (unsigned t = 0; t < ARRAY_SIZE(triangles); ++t) {
        float number[3][4] = {0}, again[4] = {0};
        for (unsigned v = 0; v < 3; ++v) {
            scene.vertex_id = triangles[t][v];
            CHECK(evaluate(MESA_SHADER_VERTEX, &scene, scene.flat, number[v]));
            CHECK(evaluate(MESA_SHADER_VERTEX, &scene, scene.corners, again) && !memcmp(again, number[v], 2 * sizeof(float)));
        }
        memcpy(scene.first, number[0], sizeof(scene.first));   /* a flat input is the first vertex's */
        for (unsigned start = 0; start < 3; ++start)
            for (unsigned p = 0; p < ARRAY_SIZE(at); ++p) {
                for (unsigned k = 0; k < 3; ++k)
                    memcpy(scene.number[k], number[(start + k) % 3], sizeof(scene.number[k]));
                scene.ij[0] = at[p][(start + 1) % 3];
                scene.ij[1] = at[p][(start + 2) % 3];
                float color[4] = {0};
                CHECK(evaluate(MESA_SHADER_FRAGMENT, &scene, FRAG_RESULT_DATA0, color));
                for (unsigned v = 0; v < 3; ++v)
                    if (fabsf(color[v] - at[p][v]) > 1e-6f) {
                        fprintf(stderr, "FAIL %s: triangle %u from corner %u, vertex %u: %f, not %f\n", fragment, t, start, v,
                                color[v], at[p][v]);
                        exit(1);
                    }
                CHECK(color[3] == (linear ? scene.attribute : 1.0f));
                ++checked;
            }
    }
    /* Only the weights are linear: the fixture's other input is perspective. */
    CHECK(scene.smooth == checked && scene.linear == (linear ? checked : 0));
    gfx_free_native(native);
    printf("PASS %s: %u weights, the rasterizer starting at every corner\n", fragment, checked);
}

/* Behind the tessellator no vertex has an index: its place in the patch tells it from the others of a triangle. */
static void
patch(const char *vertex)
{
    CHECK(compile(vertex, "weights_fs"));
    struct scene scene = {.flat = VARYING_SLOT_VAR30, .corners = VARYING_SLOT_VAR31};
    static const float places[][3] = {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}, {.25f, .5f, .25f}, {.25f, .25f, .5f}};
    for (unsigned p = 0; p < ARRAY_SIZE(places); ++p) {
        memcpy(scene.place, places[p], sizeof(scene.place));
        float flat[4] = {0}, corners[4] = {0};
        CHECK(evaluate(MESA_SHADER_TESS_EVAL, &scene, scene.flat, flat) && evaluate(MESA_SHADER_TESS_EVAL, &scene, scene.corners, corners));
        CHECK(!memcmp(flat, places[p], 2 * sizeof(float)) && !memcmp(corners, places[p], 2 * sizeof(float)));
    }
    const struct ir3_shader_variant *domain = gfx_vertex(native, 0);
    CHECK(ir3_find_output(domain, scene.flat) >= 0 && ir3_find_output(domain, scene.corners) >= 0);
    gfx_free_native(native);
    printf("PASS %s: the vertices of a patch are told apart\n", vertex);
}

static int
alone(void *context, const struct gfx_air_stage *stage)
{
    (void)context;
    refusal = NULL;
    native = gfx_compile_native_stage(GFX_FRAGMENT, stage, &refusal);
    return native ? 0 : -1;
}

int
main(int argc, char **argv)
{
    CHECK(argc == 2);
    FILE *file = fopen(argv[1], "rb");
    CHECK(file && !fseek(file, 0, SEEK_END));
    length = ftell(file);
    rewind(file);
    CHECK((library = malloc(length)) && fread(library, 1, length, file) == length);
    fclose(file);
    glsl_type_singleton_init_or_ref();

    weights("weights_fs", false);
    weights("weights_linear_fs", true);
    patch("triangle_patch_vs");
    patch("quad_patch_vs");

    /* A pipeline without the weights keeps its varyings. */
    CHECK(compile("quad_vs", "primid_fs"));
    for (unsigned slot = VARYING_SLOT_VAR30; slot <= VARYING_SLOT_VAR31; ++slot)
        CHECK(ir3_find_output(gfx_vertex(native, 0), slot) < 0);
    gfx_free_native(native);
    /* No two varyings left, or no vertex stage to number them: refused by name, not drawn wrong. */
    CHECK(!compile("crowded_vs", "crowded_fs") && strstr(refusal, "no two varyings"));
    static char error[2048];
    CHECK(gfx_translate_stage_air(library, length, "weights_fs", 1, NULL, 0, alone, NULL, error, sizeof(error)) &&
          refusal && strstr(refusal, "vertex stage"));
    puts("PASS barycentric weights: pipelines without them, too many inputs, a stage alone");
    for (unsigned i = 0; i < MESA_SHADER_STAGES; ++i)
        ralloc_free(received[i]);
    glsl_type_singleton_decref();
    free(library);
    return 0;
}
