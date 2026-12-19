/* SPDX-License-Identifier: MIT */
/*
 * The Direct object layer's render pipeline reflection through its C entry point (the shape the
 * plugin's newRenderPipelineStateWithDescriptor:options:reflection: hands its reflection out in).
 *
 * A pipeline that was created is reflected. Blender's polyline pipelines on pad1 (Step 78) were
 * refused at "Direct render pipeline reflection failed" after their shaders had compiled, and no
 * line said why. The entry point now answers a pipeline whose exact reflection the translator
 * refuses (here: a vertex descriptor with unmatched layouts) with typed
 * stage bindings and the cause. Unavailable reflection also names its cause.
 *
 * Reads the render suite's metallib (pulled_vs, flat_fs).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t attribute_index, format, offset, buffer_index; } attr_spec;
typedef struct { uint32_t buffer_index; uint64_t stride; uint32_t step_function, step_rate; } layout_spec;

enum { MTL_VERTEX_FORMAT_FLOAT3 = 30, MTL_VERTEX_FORMAT_INT = 32, MTL_VERTEX_STEP_PER_VERTEX = 1 };

void *piano_nam_air_library_create(const void *bytes, size_t length);
void piano_nam_air_library_destroy(void *);
bool piano_nam_air_render_pipeline_reflection(
    const void *vs_library, const void *vs_bytes, size_t vs_length, const char *vs_entry,
    const void *vs_constants, size_t vs_constant_count, const void *vs_linked, size_t vs_linked_count,
    uint32_t vs_depth,
    const void *fs_library, const void *fs_bytes, size_t fs_length, const char *fs_entry,
    const void *fs_constants, size_t fs_constant_count, const void *fs_linked, size_t fs_linked_count,
    uint32_t fs_depth,
    const attr_spec *attrs, size_t attr_count, const layout_spec *layouts, size_t layout_count,
    void *context, void (*visit)(void *, const void *, size_t), char *cause, size_t cause_capacity);

static char json[65536];

static void visit(void *context, const void *bytes, size_t length)
{
    (void)context;
    if (length >= sizeof(json))
        length = sizeof(json) - 1;
    memcpy(json, bytes, length);
    json[length] = 0;
}

static unsigned char *slurp(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *bytes = n > 0 ? malloc((size_t)n) : NULL;
    if (bytes && fread(bytes, 1, (size_t)n, f) != (size_t)n) {
        free(bytes);
        bytes = NULL;
    }
    fclose(f);
    *size = bytes ? (size_t)n : 0;
    return bytes;
}

static int failures;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL %s\n", what);
        ++failures;
    }
}

static bool reflect(const void *library, const unsigned char *bytes, size_t size, const char *entry,
                    const attr_spec *attrs, size_t attr_count, const layout_spec *layouts, size_t layout_count,
                    char *cause, size_t cause_capacity)
{
    json[0] = 0;
    cause[0] = 0;
    return piano_nam_air_render_pipeline_reflection(
        library, bytes, size, entry, NULL, 0, NULL, 0, 1,
        library, bytes, size, "flat_fs", NULL, 0, NULL, 0, 1,
        attrs, attr_count, layouts, layout_count, NULL, visit, cause, cause_capacity);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: %s DirectRenderTests.metallib\n", argv[0]);
        return 2;
    }
    size_t size;
    unsigned char *bytes = slurp(argv[1], &size);
    if (!bytes || size < 4 || memcmp(bytes, "MTLB", 4)) {
        printf("FAIL cannot read %s\n", argv[1]);
        return 1;
    }
    void *library = piano_nam_air_library_create(bytes, size);
    check(library != NULL, "the render metallib parses");
    if (!library)
        return 1;

    char cause[1024];
    /* pulled_vs reads attribute 0 (float3) of buffer 0 and attribute 1 (int at 4) of buffer 1. */
    const attr_spec attributes[] = {{0, MTL_VERTEX_FORMAT_FLOAT3, 0, 0}, {1, MTL_VERTEX_FORMAT_INT, 4, 1}};
    const layout_spec streams[] = {{0, 12, MTL_VERTEX_STEP_PER_VERTEX, 1}, {1, 4, MTL_VERTEX_STEP_PER_VERTEX, 1}};

    /* 1. Metal's exact answer: the descriptor's two buffers, then the function's buffer. */
    check(reflect(library, bytes, size, "pulled_vs", attributes, 2, streams, 2, cause, sizeof(cause)),
          "an ordinary pipeline is reflected");
    check(cause[0] == 0, "an exact reflection names nothing");
    check(strstr(json, "\"vertexBuffer.0\"") && strstr(json, "\"vertexBuffer.1\"") && strstr(json, "\"name\":\"offset\""),
          "the exact reflection lists the descriptor's buffers and the function's");

    /* 2. A layout no attribute names: the exact answer is refused, the pipeline is still
     *    reflected from what its stages state, and the refusal is named. */
    const layout_spec with_stray[] = {streams[0], streams[1], {2, 16, MTL_VERTEX_STEP_PER_VERTEX, 1}};
    check(reflect(library, bytes, size, "pulled_vs", attributes, 2, with_stray, 3, cause, sizeof(cause)),
          "a pipeline with a layout no attribute names is reflected");
    check(strncmp(cause, "InvalidDescriptor(VertexLayout", 29) == 0, "the refused exact answer names the layout");
    check(strstr(json, "\"name\":\"offset\"") && strstr(json, "\"name\":\"position\"") == NULL,
          "the fallback lists the function's bindings");
    check(!strstr(json, "vertexBuffer."), "the fallback adds no descriptor buffer it could not answer");
    check(strstr(cause, "without vertex descriptor buffers") && strstr(json, "\"size\":16"),
          "a layout fallback preserves typed shader arguments");

    /* 3. An attribute whose buffer has no layout at all: answered the same way. */
    check(reflect(library, bytes, size, "pulled_vs", attributes, 2, streams, 1, cause, sizeof(cause)),
          "a pipeline with an attribute over a layout-less buffer is reflected");
    check(strncmp(cause, "InvalidDescriptor(VertexLayout", 29) == 0 && strstr(json, "\"name\":\"offset\""),
          "that descriptor is refused by name and the function's bindings answer");

    /* 4. What is really wrong still fails, and says what. */
    check(!reflect(library, bytes, size, "no_such_entry", attributes, 2, streams, 2, cause, sizeof(cause)),
          "an entry outside its library is not reflected");
    check(strstr(cause, "no_such_entry") != NULL, "the missing entry is named");
    const layout_spec wrong_step[] = {streams[0], {1, 4, 7, 1}};
    check(!reflect(library, bytes, size, "pulled_vs", attributes, 2, wrong_step, 2, cause, sizeof(cause)),
          "an unknown step function is not reflected");
    check(strstr(cause, "step function 7") != NULL, "the step function is named");
    check(json[0] == 0, "a failed reflection hands out no JSON");

    piano_nam_air_library_destroy(library);
    free(bytes);
    if (failures)
        return 1;
    printf("PASS render pipeline reflection: exact, fallback for a refused descriptor, named refusals\n");
    return 0;
}
