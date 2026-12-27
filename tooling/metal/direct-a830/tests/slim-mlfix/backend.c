/* SPDX-License-Identifier: MIT */
/* The cases of cases.py through translator, compiler.c and the NIR ir3 receives, on the software
 * model of a dispatch (compute_model.h). Every word is compared with the case's. Then groups past
 * 16 bits, and what large private matrices cost.
 * usage: backend CASES ML-LIBRARY SHAPES-LIBRARY [PREFIX...], where `grids` are the groups past 16 bits and
 * `private` is what large private matrices cost */
#define MODEL_GROUP 64
#include "ir3/ir3_shader.h"

/* What the compiler tried for the kernel at hand: with its loops unrolled as asked, and without. */
enum { TRIES = 16 };
static struct { nir_shader *nir; unsigned bytes, instructions, accesses; } tried[TRIES];
static unsigned tries;

static struct ir3_shader *
model_capture(struct ir3_compiler *ir3, nir_shader *nir, const struct ir3_shader_options *options)
{
   if (tries == TRIES)
      abort();
   tried[tries].nir = nir_shader_clone(NULL, nir);
   return ir3_shader_from_nir(ir3, nir, options);
}

static struct ir3_shader_variant *
model_variant(struct ir3_shader *shader, const struct ir3_shader_key *key, bool keep)
{
   struct ir3_shader_variant *v = ir3_shader_create_variant(shader, key, keep);
   tried[tries].bytes = v ? v->info.size : 0;
   tried[tries].instructions = v ? v->info.instrs_count : 0;
   tried[tries].accesses = v ? v->info.ldp_count + v->info.stp_count : 0;
   tries++;
   return v;
}

#define ir3_shader_from_nir model_capture
#define ir3_shader_create_variant model_variant
#include "compiler.c"
#undef ir3_shader_from_nir
#undef ir3_shader_create_variant
#include "compute_model.h"

struct bytes { uint8_t *data; size_t size; };

struct test {
   char name[128], library[32], kernel[64];
   uint32_t local[3], groups[3], threadgroup;
   struct bytes in[PIANO_DIRECT_BINDINGS], want[PIANO_DIRECT_BINDINGS];
   struct { unsigned slot, offset, to; } pointers[16];
   unsigned pointer_count;
};

struct built {
   char library[32], kernel[64];
   uint32_t local[3], threadgroup;
   uint32_t subgroup, views;
   nir_shader *nir[TRIES];
   unsigned count, instructions, accesses; /* of the code that is kept, private memory as words in the text */
   char error[1024];
};

static struct built *built;
static unsigned built_count;

static int
compile_kernel(void *context, const uint32_t *words, size_t count, const char *entry,
               const struct piano_direct_air_abi *abi)
{
   struct built *b = context;
   struct piano_direct_spec specs[32];
   struct piano_direct_air_abi specialized = *abi;
   MODEL_CHECK(abi->spec_count <= ARRAY_SIZE(specs));
   for (size_t i = 0; i < abi->spec_count; ++i) {
      specs[i] = abi->specs[i];
      if (specs[i].kind == PIANO_DIRECT_SPEC_THREADGROUP_LENGTH)
         specs[i].value = ALIGN_POT(b->threadgroup, 16);
   }
   specialized.specs = specs;
   struct piano_direct_shader shader;
   const char *error = NULL;
   if (piano_direct_compile_grid_partition(PIANO_GPU_CHIP_ID, 0x1fffffffff000ull, words, count, entry, &specialized,
                                           UINT32_MAX, PIANO_GRID_WHOLE, &shader, &error)) {
      snprintf(b->error, sizeof(b->error), "%s", error);
      return -1;
   }
   b->subgroup = shader.subgroup_size;
   b->views = shader.isam_bindings;
   for (unsigned i = 0; i < tries; ++i)
      if (tried[i].bytes == shader.binary_bytes)
         b->instructions = tried[i].instructions, b->accesses = tried[i].accesses;
   free(shader.binary);
   return 0;
}

static struct built *
build(char **libraries, const struct test *c)
{
   for (unsigned i = 0; i < built_count; ++i)
      if (!strcmp(built[i].library, c->library) && !strcmp(built[i].kernel, c->kernel) &&
          !memcmp(built[i].local, c->local, sizeof(c->local)) && built[i].threadgroup == c->threadgroup)
         return &built[i];
   built = realloc(built, (built_count + 1) * sizeof(*built));
   struct built *b = memset(&built[built_count++], 0, sizeof(*b));
   strcpy(b->library, c->library), strcpy(b->kernel, c->kernel);
   memcpy(b->local, c->local, sizeof(b->local));
   b->threadgroup = c->threadgroup;

   FILE *file = fopen(libraries[!strcmp(c->library, "shapes")], "rb");
   MODEL_CHECK(file && !fseek(file, 0, SEEK_END));
   const long size = ftell(file);
   uint8_t *bytes = malloc(size);
   rewind(file);
   MODEL_CHECK(bytes && fread(bytes, 1, size, file) == (size_t)size);
   fclose(file);
   char error[1024] = "";
   tries = 0;
   if (!piano_direct_translate_linked_air(bytes, size, c->kernel, c->local, false, NULL, 0, NULL, 0,
                                          piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID), compile_kernel, b,
                                          error, sizeof(error))) {
      for (b->count = 0; b->count < tries; ++b->count)
         b->nir[b->count] = tried[b->count].nir;
   } else if (!b->error[0]) {
      snprintf(b->error, sizeof(b->error), "%s", error);
   }
   free(bytes);
   return b;
}

static unsigned
run(const struct built *b, unsigned variant, const struct test *c, char *first, size_t capacity)
{
   static struct model m;
   uint8_t *data[PIANO_DIRECT_BINDINGS] = {0};
   model_begin(&m, b->nir[variant], b->subgroup, b->views);
   memcpy(m.groups, c->groups, sizeof(m.groups));
   for (unsigned slot = 0; slot < PIANO_DIRECT_BINDINGS; ++slot)
      if (c->in[slot].size) {
         data[slot] = memcpy(malloc(c->in[slot].size), c->in[slot].data, c->in[slot].size);
         model_buffer(&m, slot, data[slot], c->in[slot].size);
      }
   for (unsigned i = 0; i < c->pointer_count; ++i)
      memcpy(data[c->pointers[i].slot] + c->pointers[i].offset, &m.root[PIANO_ROOT_FIRST_SLOT + c->pointers[i].to][0], 8);
   for (unsigned z = 0; z < c->groups[2]; ++z)
      for (unsigned y = 0; y < c->groups[1]; ++y)
         for (unsigned x = 0; x < c->groups[0]; ++x)
            model_group(&m, x, y, z);
   model_end(&m);
   unsigned wrong = 0;
   for (unsigned slot = 0; slot < PIANO_DIRECT_BINDINGS; ++slot) {
      const struct bytes *want = c->want[slot].size ? &c->want[slot] : &c->in[slot];
      for (size_t i = 0; i + 4 <= want->size; i += 4) {
         uint32_t a, g;
         memcpy(&a, want->data + i, 4), memcpy(&g, data[slot] + i, 4);
         bool pointer = false;
         for (unsigned p = 0; p < c->pointer_count; ++p)
            pointer |= c->pointers[p].slot == slot && i - c->pointers[p].offset < 8;
         if (a != g && !pointer && !wrong++)
            snprintf(first, capacity, "buffer %u word %zu: want %08x (%g), got %08x (%g)", slot, i / 4, a, uif(a), g, uif(g));
      }
      free(data[slot]);
   }
   return wrong;
}

/* Rows a 16-bit group number would write over the first ones. */
static unsigned
far_rows(char **libraries)
{
   enum { COLUMNS = 3, SOURCES = 7, ROWS = 70001 };
   static const uint32_t rows[] = {0, 1, 32767, 32768, 65534, 65535, 65536, 65537, ROWS - 1};
   static struct model m;
   struct test c = {.library = "ml", .kernel = "softmax_rows", .local = {1, 1, 1}};
   struct built *b = build(libraries, &c);
   MODEL_CHECK(b->count);
   float in[COLUMNS * SOURCES], *out = calloc(ROWS * COLUMNS, sizeof(float));
   uint32_t size[2] = {COLUMNS, SOURCES};
   unsigned wrong = 0, written = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(in); ++i)
      in[i] = i * 5 % 11;
   model_begin(&m, b->nir[b->count - 1], b->subgroup, b->views);
   model_buffer(&m, 0, in, sizeof(in)), model_buffer(&m, 1, out, ROWS * COLUMNS * sizeof(float));
   model_buffer(&m, 2, size, sizeof(size));
   for (unsigned r = 0; r < ARRAY_SIZE(rows); ++r)
      model_group(&m, rows[r], 0, 0);
   model_end(&m);
   for (unsigned r = 0; r < ARRAY_SIZE(rows); ++r) {
      const float *x = in + rows[r] % SOURCES * COLUMNS, most = MAX3(x[0], x[1], x[2]);
      const double sum = exp2(x[0] - most) + exp2(x[1] - most) + exp2(x[2] - most);
      for (unsigned i = 0; i < COLUMNS; ++i)
         wrong += !(fabs(out[rows[r] * COLUMNS + i] - (exp2(x[i] - most) / sum + rows[r])) <= 0.0079);
   }
   for (unsigned i = 0; i < ROWS * COLUMNS; ++i)
      written += out[i] != 0;
   if (wrong || written > ARRAY_SIZE(rows) * COLUMNS)
      printf("softmax rows past 65535: %u wrong, %u words written\n", wrong, written);
   free(out);
   return wrong || written > ARRAY_SIZE(rows) * COLUMNS;
}

/* A position of a group and the size of the grid, each past 16 bits on every axis. */
static unsigned
far_groups(char **libraries)
{
   static const uint32_t at[][3] = {{0, 0, 0}, {65535, 65535, 65535}, {65536, 1, 2}, {3, 65537, 4}, {5, 6, 70000}, {70000, 131071, 65536}};
   static struct model m;
   struct test c = {.library = "ml", .kernel = "group_stride", .local = {4, 2, 1}};
   struct built *b = build(libraries, &c);
   MODEL_CHECK(b->count);
   const uint32_t groups[3] = {70001, 131072, 65537}, stride[4] = {3, 70001, 65537, 5};
   unsigned wrong = 0;
   for (unsigned n = 0; n < ARRAY_SIZE(at); ++n) {
      uint32_t out[1024] = {0};
      model_begin(&m, b->nir[b->count - 1], b->subgroup, b->views);
      memcpy(m.groups, groups, sizeof(groups));
      model_buffer(&m, 1, out, sizeof(out)), model_buffer(&m, 2, (void *)stride, sizeof(stride));
      model_group(&m, at[n][0], at[n][1], at[n][2]);
      model_end(&m);
      const uint32_t x = at[n][0] * stride[0], far = x + at[n][1] * stride[1] + at[n][2] * stride[2];
      const uint32_t want = (groups[0] + groups[1] + groups[2]) * stride[3] + at[n][0] * 4 + at[n][1] * 2 * 3 + at[n][2] * 5 + x;
      bool found = false; /* the eight threads write one word, any of them last */
      for (unsigned t = 0; t < 8; ++t)
         found |= out[far & 1023] == want + t % 4 + t / 4 * 3;
      if (!found)
         printf("group %u,%u,%u: %#x, not %#x\n", at[n][0], at[n][1], at[n][2], out[far & 1023], want), wrong++;
   }
   return wrong;
}

/* Matrices in private memory whose loops ask to be unrolled. That leaves 12 words of six by six in private
 * memory, which its loops do not; halves of eight by eight need none so, and 330 as loops. 24 by 24 would be
 * 37714 instructions. */
static unsigned
private_traffic(char **libraries)
{
   static const struct { const char *kernel; unsigned accesses, instructions; } most[] = {
      {"tiles4_f32", 0, 8192}, {"tiles6_f32", 0, 8192}, {"tiles8_f16", 0, 8192}, {"tiles24_f32", UINT_MAX, 8192},
   };
   unsigned bad = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(most); ++i) {
      struct test c = {.library = "ml", .local = {32, 1, 1}};
      strcpy(c.kernel, most[i].kernel);
      const struct built *b = build(libraries, &c);
      const bool over = !b->count || b->accesses > most[i].accesses || b->instructions > most[i].instructions;
      printf("%s: %u words of private memory in %u instructions, %u tried%s\n", c.kernel, b->accesses, b->instructions,
             b->count, over ? ": too many" : "");
      bad += over;
   }
   return bad;
}

static struct bytes
unhex(const char *hex)
{
   struct bytes b = {malloc(strlen(hex) / 2 + 1), strlen(hex) / 2};
   for (size_t i = 0; i < b.size; ++i) {
      unsigned byte;
      MODEL_CHECK(sscanf(hex + 2 * i, "%2x", &byte) == 1);
      b.data[i] = byte;
   }
   return b;
}

static bool
finish(char **libraries, struct test *c, unsigned *ran)
{
   char first[1200] = "";
   const struct built *b = build(libraries, c);
   unsigned wrong = !b->count;
   if (wrong)
      snprintf(first, sizeof(first), "%s", b->error);
   for (unsigned i = 0; i < b->count && !wrong; ++i)
      wrong = run(b, i, c, first, sizeof(first));
   if (wrong)
      printf("%s: %u wrong, %s\n", c->name, wrong, first);
   ++*ran;
   for (unsigned slot = 0; slot < PIANO_DIRECT_BINDINGS; ++slot)
      free(c->in[slot].data), free(c->want[slot].data);
   return wrong;
}

int
main(int argc, char **argv)
{
   if (argc < 4)
      return 2;
   glsl_type_singleton_init_or_ref();
   setvbuf(stdout, NULL, _IOLBF, 0);
   FILE *file = fopen(argv[1], "r");
   MODEL_CHECK(file);
   static struct test c;
   char *line = NULL;
   size_t capacity = 0;
   unsigned ran = 0, bad = 0;
   bool chosen = false;
   while (getline(&line, &capacity, file) > 0) {
      line[strcspn(line, "\n")] = 0;
      if (!strncmp(line, "case ", 5)) {
         bad += chosen && finish(argv + 2, &c, &ran);
         memset(&c, 0, sizeof(c));
         MODEL_CHECK(sscanf(line, "case %127s %31s %63s %u,%u,%u %u,%u,%u %u", c.name, c.library, c.kernel, c.local,
                            c.local + 1, c.local + 2, c.groups, c.groups + 1, c.groups + 2, &c.threadgroup) == 10);
         chosen = argc == 4;
         for (int i = 4; i < argc; ++i)
            chosen |= !strncmp(c.name, argv[i], strlen(argv[i]));
      } else if (chosen && !strncmp(line, "ptr ", 4)) {
         MODEL_CHECK(c.pointer_count < ARRAY_SIZE(c.pointers));
         unsigned *p = &c.pointers[c.pointer_count++].slot;
         MODEL_CHECK(sscanf(line, "ptr %u %u %u", p, p + 1, p + 2) == 3);
      } else if (chosen && strcmp(line, "end")) {
         const bool in = !strncmp(line, "in ", 3);
         char *hex;
         const unsigned long slot = strtoul(strchr(line, ' '), &hex, 10);
         MODEL_CHECK((in || !strncmp(line, "want ", 5)) && slot < PIANO_DIRECT_BINDINGS);
         (in ? c.in : c.want)[slot] = unhex(hex + strspn(hex, " "));
      }
   }
   bad += chosen && finish(argv + 2, &c, &ran);
   for (int i = 4; i <= argc; ++i) {
      const char *what = i < argc ? argv[i] : argc == 4 ? NULL : "";
      if (!what || !strcmp(what, "grids"))
         bad += far_rows(argv + 2) + far_groups(argv + 2), ran += 2;
      if (!what || !strcmp(what, "private"))
         bad += private_traffic(argv + 2), ran++;
   }
   printf("%u cases, %u bad\n", ran, bad);
   return bad || !ran;
}
