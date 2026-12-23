/*
 * Runtime for CFFunctionInstrumentationPass (summary tracing).
 *
 * The pass gives every instrumented function a slot (struct cff_slot, laid
 * out identically in CFFunctionInstrumentation.cpp) and inserts an inline
 * fast path before each return:
 *
 *     value = leaf[0] & slot->masks[0];       (one leaf), or for more
 *     value = hash(leaf[i] & slot->masks[i])   leaves (see cff_leaf_hash)
 *     slot->calls++;
 *     if (slot->state != CFF_DISABLED &&
 *         (__cff_sequence_mode ||
 *          (slot->state != CFF_DONE &&
 *           (slot->state == CFF_UNSEEN || value != slot->first))))
 *       __cff_record_slow_v3(slot, value, leaves);   (leaves: NULL for one leaf)
 *     if (slot->override)                    (single integer results only)
 *       ret = (ret & ~mask) | (__cff_override(slot, value) & mask);
 *
 * So the slow path below only runs on a function's first call and when it
 * returns a value different from its first one, until CFF_MAX_VALUES
 * distinct values have been seen. No I/O happens while the program runs; at
 * exit one line per called function is written to
 *
 *     $CFF_OUTPUT_DIR/cff_summary_<pid>.txt   (default: current directory)
 *
 * Tracing is enabled only if instrument_flag.txt exists in the current
 * directory at the first instrumented call, or if CFF_ENABLE=1 is set.
 *
 * Run-time selection (CFF_SELECT=<file>): only functions listed in the file
 * are recorded; every other instrumented function is disabled on its first
 * call and skipped by the fast path from then on. The file holds one mangled
 * function name per line; only the first whitespace-separated token of a
 * line is used, so traced_functions.txt lines work as is, and empty lines and
 * lines starting with '#' are ignored. Without CFF_SELECT every instrumented
 * function is recorded. If the file cannot be read, tracing is disabled and
 * a warning is printed, rather than silently recording everything.
 *
 * Sequence mode (CFF_SEQUENCE=1, in addition to enabling tracing): every
 * return is recorded, in order, so the exact sequence of results across all
 * functions is kept. Records go to an in-memory buffer that is written with
 * write() whenever it fills up:
 *
 *     cff_seq_<pid>.bin     records: varint(id) zigzag-varint(value)
 *                           varint(repeat), where repeat counts identical
 *                           consecutive records (same function and value)
 *     cff_seq_<pid>.names   "<id>\t<function>\t<module>" per line
 *
 * Ids are assigned per process in order of first call. Decode with
 * CFFunctionInstrumentation/decode_sequence.py. Records still in the buffer
 * are lost if the process dies or leaves via _exit() without __cff_dump().
 *
 * Results with several leaves (struct fields returned by value or through an
 * sret argument, 64-bit chunks of wide integers; see
 * CFFunctionInstrumentation.cpp): values are compared by the hash of their
 * leaves, and the summary prints each value as its leaves joined by ':'.
 * Sequence mode records the hash.
 *
 * Masks (CFF_MASK=<file>): lines "<mangled name> <mask>[,<mask>...]" (C
 * integer syntax, e.g. 0xff) AND leaf i of that function with mask i before
 * it is compared or recorded, e.g. to keep only the kind in a packed
 * AliasResult. Missing masks stay all ones. Applied from the function's first
 * call on.
 *
 * Wide functions (CFF_WIDE=<file>, names as for CFF_SELECT): instead of
 * stopping at CFF_MAX_VALUES, every distinct value is counted, in one
 * growing hash table per function name shared by all its slots. The fast
 * path is unchanged: a wide function does not reach CFF_DONE, so every call
 * returning something other than its slot's first value goes to the slow
 * path; all other functions keep the cheap summary. A function with more
 * than CFF_WIDE_MAX distinct values (default 100) is saturated: its slots go
 * back to CFF_DONE (cheap again) and it is reported as "saturated", so the
 * cap decides which functions get full distributions. At exit,
 * cff_wide_<pid>.tsv gets one line per wide function:
 *     <function> <complete|saturated> <distinct> <unattributed>
 *     <value>=<count>,...
 * Merge with merge_wide.py. The summary line of a wide function is written
 * as before (first 8 values).
 *
 * Overrides (CFF_OVERRIDE=<file>, for the lattice experiments): replace a
 * function's result at run time. Lines
 *     <mangled name> <from> <to> [<nth>]
 * (C integer syntax; <from> may be '*' for any value) make the function
 * return <to> instead of <from>; with <nth>, only the nth time (1-based, per
 * process) it returns <from>. Values are the recorded (masked) values: the
 * bits outside the CFF_MASK mask keep their original value, e.g. "0 1" on a
 * masked AliasResult::alias turns NoAlias into MayAlias and keeps the offset
 * bits. The first matching line of a function wins. Only results that are a
 * single integer of at most 64 bits, returned by value, can be overridden
 * (the pass emits the hook only for those); i1 results take 0 and 1.
 * Overrides work whether or not tracing is enabled, and the summary records
 * the original value. If the file cannot be read or a line is malformed, the
 * program aborts: an experiment must not run without its override. At exit,
 * if a listed function was called, cff_override_<pid>.tsv gets one line per
 * line of the file whose function was called:
 *     <function> <from> <to> <nth or 0> <matched> <applied>
 * where matched counts the returns of <from> and applied the replacements.
 *
 * Output format, one tab-separated line per function:
 *     <function> <module> <calls> <status> <num values> <v1,v2,...>
 * where a value with several leaves is written as <l0>:<l1>:...
 * status is "constant", "varied", or "overflow" (more than CFF_MAX_VALUES
 * distinct values; only the first CFF_MAX_VALUES are listed).
 *
 * Build: cc -O2 -fPIC -c cff_runtime.c -o cff_runtime.o
 * Must not itself be compiled with the instrumenting clang.
 *
 * The slot layout is an ABI between this file and the pass; the entry point
 * carries its version (__cff_record_slow_v3: leaves, masks and overrides), so linking a
 * program instrumented by a different version fails instead of corrupting
 * slots.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#define CFF_MAX_VALUES 8
#define CFF_MAX_LEAVES 8
/* Multiplier of the leaf hash; must match CFFHashMul in the pass. */
#define CFF_HASH_MUL 0x100000001b3ULL

enum {
  CFF_UNSEEN = 0,   /* never called */
  CFF_CONSTANT = 1, /* only ever returned `first` */
  CFF_VARIED = 2,   /* returned 2..CFF_MAX_VALUES distinct values */
  CFF_DONE = 3,     /* overflowed: summary complete, fast path skips it
                       unless sequence mode is on */
  CFF_DISABLED = 4  /* not selected, or tracing off: never recorded */
};

/* Must match the struct type built in CFFunctionInstrumentation.cpp. */
struct cff_slot {
  int64_t first;
  uint64_t calls;
  int32_t state;
  int32_t num_values; /* CFF_MAX_VALUES + 1 means overflow */
  const char *name;   /* "<function>\t<module>" */
  struct cff_slot *next;
  int64_t values[CFF_MAX_VALUES];
  int64_t id; /* sequence-mode id, assigned at first call */
  int64_t *leaf_values; /* num_leaves > 1: leaves of values[i] at
                           [i * num_leaves], allocated at first call */
  int32_t num_leaves;   /* set by the pass */
  int32_t reserved;     /* wide functions: 1 + member index */
  int32_t override;     /* CFF_OVERRIDE: 1 + index of the first entry */
  int32_t padding;
  uint64_t masks[];     /* num_leaves entries, all ones by default */
};

/* The value the fast path compares: the leaf itself, or a hash of all. */
static int64_t cff_leaf_hash(const int64_t *leaves, int n) {
  uint64_t h = (uint64_t)leaves[0];
  for (int i = 1; i < n; ++i)
    h = (h ^ (uint64_t)leaves[i]) * CFF_HASH_MUL;
  return (int64_t)h;
}

/* Read by the inline fast path: when set, every return calls the runtime. */
int __cff_sequence_mode;

static struct cff_slot *cff_slots; /* every slot that was called */
static int cff_initialized;
static int cff_enabled;
static volatile int cff_lock_word;
static int64_t cff_next_id;

/* Name sets (CFF_SELECT, CFF_WIDE): open-addressing sets of 64-bit FNV-1a
   hashes of function names. table == NULL: no file given. */
struct cff_name_set {
  uint64_t *table;
  size_t mask;
};
static struct cff_name_set cff_select_set; /* empty: record everything */
static struct cff_name_set cff_wide_set;   /* empty: no wide functions */

static uint64_t cff_hash(const char *s, size_t n) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < n; ++i) {
    h ^= (unsigned char)s[i];
    h *= 1099511628211ULL;
  }
  return h ? h : 1; /* 0 marks an empty table entry */
}

static void cff_set_insert(struct cff_name_set *set, uint64_t h) {
  size_t i = h & set->mask;
  while (set->table[i] && set->table[i] != h)
    i = (i + 1) & set->mask;
  set->table[i] = h;
}

/* Whether the function of slot name "<function>\t<module>" is in the set. */
static int cff_set_contains(const struct cff_name_set *set, const char *name) {
  if (!set->table)
    return 0;
  uint64_t h = cff_hash(name, strcspn(name, "\t"));
  for (size_t i = h & set->mask; set->table[i]; i = (i + 1) & set->mask)
    if (set->table[i] == h)
      return 1;
  return 0;
}

static int cff_selected(const char *name) {
  return !cff_select_set.table || cff_set_contains(&cff_select_set, name);
}

/* Load a name file (CFF_SELECT, CFF_WIDE) into set. Returns 0 if it cannot
   be read. */
static int cff_load_name_set(struct cff_name_set *set, const char *path) {
  FILE *in = fopen(path, "r");
  if (!in)
    return 0;
  size_t lines = 0;
  for (int c; (c = getc(in)) != EOF;)
    lines += c == '\n';
  size_t size = 16;
  while (size < 2 * (lines + 1))
    size *= 2;
  set->table = calloc(size, sizeof(uint64_t));
  if (!set->table) {
    fclose(in);
    return 0;
  }
  set->mask = size - 1;
  rewind(in);
  char *line = NULL;
  size_t cap = 0;
  ssize_t len;
  while ((len = getline(&line, &cap, in)) > 0) {
    size_t start = strspn(line, " \t");
    size_t n = strcspn(line + start, " \t\r\n");
    if (n && line[start] != '#')
      cff_set_insert(set, cff_hash(line + start, n));
  }
  free(line);
  fclose(in);
  return 1;
}

/* Masks (CFF_MASK): open-addressing table keyed by name hash. */
struct cff_mask_entry {
  uint64_t hash; /* 0: empty */
  int n;
  uint64_t masks[CFF_MAX_LEAVES];
};
static struct cff_mask_entry *cff_mask_table;
static size_t cff_mask_mask;

/* Load the CFF_MASK file. Returns 0 if it cannot be read or is malformed. */
static int cff_load_masks(const char *path) {
  FILE *in = fopen(path, "r");
  if (!in)
    return 0;
  size_t lines = 0;
  for (int c; (c = getc(in)) != EOF;)
    lines += c == '\n';
  size_t size = 16;
  while (size < 2 * (lines + 1))
    size *= 2;
  cff_mask_table = calloc(size, sizeof(*cff_mask_table));
  if (!cff_mask_table) {
    fclose(in);
    return 0;
  }
  cff_mask_mask = size - 1;
  rewind(in);
  char *line = NULL;
  size_t cap = 0;
  ssize_t len;
  int ok = 1;
  while (ok && (len = getline(&line, &cap, in)) > 0) {
    size_t start = strspn(line, " \t");
    size_t n = strcspn(line + start, " \t\r\n");
    if (!n || line[start] == '#')
      continue;
    uint64_t h = cff_hash(line + start, n);
    struct cff_mask_entry e = {h, 0, {0}};
    char *p = line + start + n;
    while (e.n < CFF_MAX_LEAVES) {
      char *end;
      p += strspn(p, " \t,");
      if (!*p || *p == '\n' || *p == '\r')
        break;
      e.masks[e.n] = strtoull(p, &end, 0);
      if (end == p) {
        ok = 0;
        break;
      }
      e.n++;
      p = end;
    }
    if (!e.n)
      ok = 0;
    size_t i = h & cff_mask_mask;
    while (cff_mask_table[i].hash && cff_mask_table[i].hash != h)
      i = (i + 1) & cff_mask_mask;
    cff_mask_table[i] = e;
  }
  free(line);
  fclose(in);
  return ok;
}

/* Apply the CFF_MASK entry of s, if any, to its mask array. */
static void cff_apply_masks(struct cff_slot *s) {
  if (!cff_mask_table)
    return;
  uint64_t h = cff_hash(s->name, strcspn(s->name, "\t"));
  for (size_t i = h & cff_mask_mask; cff_mask_table[i].hash;
       i = (i + 1) & cff_mask_mask)
    if (cff_mask_table[i].hash == h) {
      for (int j = 0; j < cff_mask_table[i].n && j < s->num_leaves; ++j)
        s->masks[j] = cff_mask_table[i].masks[j];
      return;
    }
}

static void cff_path(char *path, size_t size, const char *stem,
                     const char *ext);

/* Wide functions (CFF_WIDE): every distinct value with its count, in one
   growing hash table per function name, shared by all slots of that
   function (one per module that defines it). slot->reserved holds the
   index + 1 of the slot's entry in cff_members. A slot's first value is not
   counted on the hot path; its count is derived at exit from the slot's call
   count. Once a table holds cff_wide_max values, it is saturated: its slots
   are set to CFF_DONE (back to the cheap fast path) and later calls are only
   counted as unattributed. */
struct cff_wide {
  const char *name;        /* slot name of the first slot: "<fn>\t<module>" */
  int num_leaves;
  int saturated;
  size_t cap, n;           /* table size (power of two), distinct values */
  int64_t *keys;           /* value, or leaf hash */
  uint64_t *counts;        /* 0: empty entry */
  int64_t *leaves;         /* num_leaves > 1: cap * num_leaves leaves */
  struct cff_member *members;
};
struct cff_member {
  struct cff_slot *slot;
  struct cff_wide *w;
  uint64_t recorded;       /* calls counted in w for values != first */
  uint64_t first_count;    /* set at saturation */
  struct cff_member *next; /* next slot of the same table */
};
static struct cff_wide **cff_wide_by_pos; /* parallel to cff_wide_set.table */
static struct cff_member **cff_members;
static size_t cff_num_members, cff_members_cap;
static size_t cff_wide_max = 100; /* CFF_WIDE_MAX */

/* Position of the slot's function in cff_wide_set, or -1. */
static long cff_wide_pos(const char *name) {
  if (!cff_wide_set.table)
    return -1;
  uint64_t h = cff_hash(name, strcspn(name, "\t"));
  for (size_t i = h & cff_wide_set.mask; cff_wide_set.table[i];
       i = (i + 1) & cff_wide_set.mask)
    if (cff_wide_set.table[i] == h)
      return (long)i;
  return -1;
}

static size_t cff_wide_index(int64_t key, size_t cap) {
  uint64_t h = (uint64_t)key * 0x9e3779b97f4a7c15ULL;
  return (size_t)(h ^ (h >> 29)) & (cap - 1);
}

static int cff_wide_alloc(struct cff_wide *w, size_t cap) {
  w->keys = calloc(cap, sizeof(int64_t));
  w->counts = calloc(cap, sizeof(uint64_t));
  w->leaves = w->num_leaves > 1
                  ? calloc(cap * w->num_leaves, sizeof(int64_t))
                  : NULL;
  w->cap = cap;
  return w->keys && w->counts && (w->num_leaves <= 1 || w->leaves);
}

/* Add count calls of value to w. Unless force, a new value is refused once
   w holds cff_wide_max values. Returns 1 if the value was new, 0 if known,
   -1 if refused (full or out of memory). */
static int cff_wide_add(struct cff_wide *w, int64_t value,
                        const int64_t *leaves, uint64_t count, int force) {
  int k = w->num_leaves;
  size_t i = cff_wide_index(value, w->cap);
  while (w->counts[i] && w->keys[i] != value)
    i = (i + 1) & (w->cap - 1);
  if (w->counts[i]) {
    w->counts[i] += count;
    return 0;
  }
  if (!count)
    return 0;
  if (!force && w->n >= cff_wide_max)
    return -1;
  if (2 * (w->n + 1) > w->cap) {
    struct cff_wide old = *w;
    if (!cff_wide_alloc(w, 2 * old.cap)) {
      free(w->keys);
      free(w->counts);
      free(w->leaves);
      *w = old;
      return -1;
    }
    for (size_t j = 0; j < old.cap; ++j) {
      if (!old.counts[j])
        continue;
      size_t t = cff_wide_index(old.keys[j], w->cap);
      while (w->counts[t])
        t = (t + 1) & (w->cap - 1);
      w->keys[t] = old.keys[j];
      w->counts[t] = old.counts[j];
      if (k > 1)
        memcpy(w->leaves + t * k, old.leaves + j * k, k * sizeof(int64_t));
    }
    free(old.keys);
    free(old.counts);
    free(old.leaves);
    i = cff_wide_index(value, w->cap);
    while (w->counts[i])
      i = (i + 1) & (w->cap - 1);
  }
  w->keys[i] = value;
  w->counts[i] = count;
  if (k > 1 && leaves)
    memcpy(w->leaves + i * k, leaves, k * sizeof(int64_t));
  ++w->n;
  return 1;
}

/* Make s a member of its function's table, creating the table on first
   use. Returns 0 if out of memory (s then keeps the plain summary). */
static int cff_wide_start(struct cff_slot *s, long pos) {
  if (!cff_wide_by_pos) {
    cff_wide_by_pos = calloc(cff_wide_set.mask + 1, sizeof(*cff_wide_by_pos));
    if (!cff_wide_by_pos)
      return 0;
  }
  struct cff_wide *w = cff_wide_by_pos[pos];
  if (!w) {
    w = calloc(1, sizeof(*w));
    if (!w)
      return 0;
    w->name = s->name;
    w->num_leaves = s->num_leaves;
    if (!cff_wide_alloc(w, 64)) {
      free(w->keys);
      free(w->counts);
      free(w->leaves);
      free(w);
      return 0;
    }
    cff_wide_by_pos[pos] = w;
  }
  if (w->num_leaves != s->num_leaves)
    return 0; /* same name, different result type (name clash) */
  if (cff_num_members == cff_members_cap) {
    size_t cap = cff_members_cap ? 2 * cff_members_cap : 256;
    struct cff_member **grown = realloc(cff_members, cap * sizeof(*grown));
    if (!grown)
      return 0;
    cff_members = grown;
    cff_members_cap = cap;
  }
  struct cff_member *m = calloc(1, sizeof(*m));
  if (!m)
    return 0;
  m->slot = s;
  m->w = w;
  m->next = w->members;
  w->members = m;
  cff_members[cff_num_members++] = m;
  s->reserved = (int32_t)cff_num_members;
  if (w->saturated) {
    s->state = CFF_DONE;
  }
  return 1;
}

/* Stop counting w: its slots go back to the cheap fast path. */
static void cff_wide_saturate(struct cff_wide *w) {
  w->saturated = 1;
  for (struct cff_member *m = w->members; m; m = m->next) {
    uint64_t calls = m->slot->calls;
    m->first_count = calls > m->recorded ? calls - m->recorded : 0;
    m->slot->state = CFF_DONE;
  }
}

/* Count one call of member m that returned value (!= the slot's first).
   Returns 1 if the value is new to the function. */
static int cff_wide_record(struct cff_member *m, int64_t value,
                           const int64_t *leaves) {
  if (m->w->saturated)
    return 0;
  int r = cff_wide_add(m->w, value, leaves, 1, 0);
  if (r < 0) {
    cff_wide_saturate(m->w);
    return 0;
  }
  ++m->recorded;
  return r;
}

static void cff_print_leaves(FILE *out, const int64_t *leaves, int k) {
  for (int j = 0; j < k; ++j)
    fprintf(out, j ? ":%lld" : "%lld", (long long)leaves[j]);
}

/* Write cff_wide_<pid>.tsv, one line per wide function:
       <function> <status> <distinct> <unattributed> <value>=<count>,...
   status is "complete" or "saturated" (more than CFF_WIDE_MAX distinct
   values; the values listed are those seen before saturation, and
   unattributed counts the calls after it). */
static void cff_dump_wide(void) {
  if (!cff_wide_by_pos)
    return;
  /* Add each slot's first value with its derived count. */
  for (size_t x = 0; x < cff_num_members; ++x) {
    struct cff_member *m = cff_members[x];
    struct cff_slot *s = m->slot;
    uint64_t count = m->w->saturated
                         ? m->first_count
                         : (s->calls > m->recorded ? s->calls - m->recorded
                                                   : 0);
    const int64_t *leaves = s->num_leaves > 1 ? s->leaf_values : NULL;
    cff_wide_add(m->w, s->first, leaves, count, 1);
  }
  char path[4096];
  cff_path(path, sizeof(path), "cff_wide", ".tsv");
  FILE *out = fopen(path, "a");
  if (!out)
    return;
  for (size_t pos = 0; pos <= cff_wide_set.mask; ++pos) {
    struct cff_wide *w = cff_wide_by_pos[pos];
    if (!w)
      continue;
    uint64_t calls = 0, counted = 0;
    for (struct cff_member *m = w->members; m; m = m->next)
      calls += m->slot->calls;
    for (size_t i = 0; i < w->cap; ++i)
      counted += w->counts[i];
    size_t n = strcspn(w->name, "\t");
    fprintf(out, "%.*s\t%s\t%zu\t%llu\t", (int)n, w->name,
            w->saturated ? "saturated" : "complete", w->n,
            (unsigned long long)(calls > counted ? calls - counted : 0));
    int first = 1;
    for (size_t i = 0; i < w->cap; ++i) {
      if (!w->counts[i])
        continue;
      if (!first)
        fputc(',', out);
      first = 0;
      if (w->num_leaves > 1)
        cff_print_leaves(out, w->leaves + i * w->num_leaves, w->num_leaves);
      else
        fprintf(out, "%lld", (long long)w->keys[i]);
      fprintf(out, "=%llu", (unsigned long long)w->counts[i]);
    }
    fputc('\n', out);
  }
  fclose(out);
}

/* Sequence mode state. */
#define CFF_BUF_SIZE (1 << 20)
static unsigned char cff_buf[CFF_BUF_SIZE];
static size_t cff_buf_len;
static int cff_seq_fd = -1;
static int64_t cff_last_id = -1, cff_last_value;
static uint64_t cff_last_repeat;

/* Overrides (CFF_OVERRIDE): one entry per line, in file order. */
struct cff_override_entry {
  char *name;    /* mangled function name */
  uint64_t hash; /* cff_hash of name */
  int any;       /* from is '*' */
  int64_t from, to;
  uint64_t nth;  /* 0: every time */
  uint64_t matched, applied;
  int called;    /* some slot of this function was called */
};
static struct cff_override_entry *cff_overrides;
static size_t cff_num_overrides;

/* Load the CFF_OVERRIDE file; returns 0 if it cannot be read or a line is
   malformed. */
static int cff_load_overrides(const char *path) {
  FILE *in = fopen(path, "r");
  if (!in)
    return 0;
  char *line = NULL;
  size_t cap = 0, alloc = 0;
  ssize_t len;
  int ok = 1;
  while (ok && (len = getline(&line, &cap, in)) > 0) {
    char *p = line + strspn(line, " \t");
    size_t n = strcspn(p, " \t\r\n");
    if (!n || *p == '#')
      continue;
    struct cff_override_entry e = {0};
    e.name = strndup(p, n);
    e.hash = cff_hash(p, n);
    p += n;
    char *end;
    p += strspn(p, " \t");
    if (*p == '*' && p[1] && strchr(" \t", p[1])) {
      e.any = 1;
      p++;
    } else {
      e.from = (int64_t)strtoull(p, &end, 0);
      ok &= end != p;
      p = end;
    }
    p += strspn(p, " \t");
    e.to = (int64_t)strtoull(p, &end, 0);
    ok &= end != p;
    p = end + strspn(end, " \t");
    if (ok && *p && !strchr("\r\n", *p)) {
      e.nth = strtoull(p, &end, 0);
      ok &= end != p && e.nth > 0;
      p = end + strspn(end, " \t\r\n");
      ok &= !*p;
    }
    if (!ok || !e.name) {
      ok = 0;
      break;
    }
    if (cff_num_overrides == alloc) {
      alloc = alloc ? 2 * alloc : 16;
      cff_overrides = realloc(cff_overrides, alloc * sizeof(e));
      if (!cff_overrides) {
        ok = 0;
        break;
      }
    }
    cff_overrides[cff_num_overrides++] = e;
  }
  free(line);
  fclose(in);
  return ok;
}

/* 1 + index of the first override entry of s's function, or 0. */
static int32_t cff_find_override(const struct cff_slot *s) {
  size_t n = strcspn(s->name, "\t");
  uint64_t h = cff_hash(s->name, n);
  for (size_t i = 0; i < cff_num_overrides; ++i)
    if (cff_overrides[i].hash == h && strlen(cff_overrides[i].name) == n &&
        !strncmp(cff_overrides[i].name, s->name, n))
      return (int32_t)i + 1;
  return 0;
}

static void cff_lock(void) {
  while (__atomic_exchange_n(&cff_lock_word, 1, __ATOMIC_ACQUIRE))
    while (__atomic_load_n(&cff_lock_word, __ATOMIC_RELAXED))
      ;
}

static void cff_unlock(void) {
  __atomic_store_n(&cff_lock_word, 0, __ATOMIC_RELEASE);
}

static void cff_path(char *path, size_t size, const char *stem,
                     const char *ext) {
  const char *dir = getenv("CFF_OUTPUT_DIR");
  snprintf(path, size, "%s/%s_%d%s", dir && *dir ? dir : ".", stem,
           (int)getpid(), ext);
}

static void cff_flush_buffer(void) {
  size_t done = 0;
  while (cff_seq_fd >= 0 && done < cff_buf_len) {
    ssize_t n = write(cff_seq_fd, cff_buf + done, cff_buf_len - done);
    if (n <= 0)
      break;
    done += (size_t)n;
  }
  cff_buf_len = 0;
}

static void cff_put_varint(uint64_t v) {
  while (v >= 0x80) {
    cff_buf[cff_buf_len++] = (unsigned char)(v | 0x80);
    v >>= 7;
  }
  cff_buf[cff_buf_len++] = (unsigned char)v;
}

/* Emit the pending (run-length encoded) record. Caller holds the lock. */
static void cff_emit_pending(void) {
  if (cff_last_id < 0)
    return;
  if (cff_buf_len > CFF_BUF_SIZE - 32)
    cff_flush_buffer();
  uint64_t zz = ((uint64_t)cff_last_value << 1) ^
                (uint64_t)(cff_last_value >> 63);
  cff_put_varint((uint64_t)cff_last_id);
  cff_put_varint(zz);
  cff_put_varint(cff_last_repeat);
  cff_last_id = -1;
}

static void cff_record_sequence(struct cff_slot *s, int64_t value) {
  if (s->id == cff_last_id && value == cff_last_value) {
    ++cff_last_repeat;
    return;
  }
  cff_emit_pending();
  cff_last_id = s->id;
  cff_last_value = value;
  cff_last_repeat = 1;
}

static void cff_dump_sequence(void) {
  if (cff_seq_fd < 0)
    return;
  cff_emit_pending();
  cff_flush_buffer();
  close(cff_seq_fd);
  cff_seq_fd = -1;
  char path[4096];
  cff_path(path, sizeof(path), "cff_seq", ".names");
  FILE *out = fopen(path, "w");
  if (!out)
    return;
  for (struct cff_slot *s = cff_slots; s; s = s->next)
    fprintf(out, "%lld\t%s\n", (long long)s->id, s->name);
  fclose(out);
}

static void cff_dump(void) {
  static int dumped;
  if (!cff_enabled || !cff_slots || dumped)
    return;
  cff_lock();
  dumped = 1;
  __cff_sequence_mode = 0;
  cff_dump_sequence();
  cff_unlock();
  char path[4096];
  cff_path(path, sizeof(path), "cff_summary", ".txt");
  /* Append: a process may hold several copies of this runtime (one per
     shared library), each dumping its own slots. */
  FILE *out = fopen(path, "a");
  if (!out)
    return;
  cff_lock();
  for (struct cff_slot *s = cff_slots; s; s = s->next) {
    int n = s->num_values;
    const char *status = n > CFF_MAX_VALUES ? "overflow"
                         : n > 1            ? "varied"
                                            : "constant";
    if (n > CFF_MAX_VALUES)
      n = CFF_MAX_VALUES;
    fprintf(out, "%s\t%llu\t%s\t%d\t", s->name, (unsigned long long)s->calls,
            status, s->num_values);
    for (int i = 0; i < n; ++i) {
      if (s->num_leaves <= 1 || !s->leaf_values) {
        fprintf(out, i ? ",%lld" : "%lld", (long long)s->values[i]);
        continue;
      }
      if (i)
        fputc(',', out);
      for (int j = 0; j < s->num_leaves; ++j)
        fprintf(out, j ? ":%lld" : "%lld",
                (long long)s->leaf_values[i * s->num_leaves + j]);
    }
    fputc('\n', out);
  }
  fclose(out);
  cff_dump_wide();
  cff_unlock();
}

/* Flush the summary explicitly, for processes that leave via _exit(). */
void __cff_dump(void) { cff_dump(); }

/* Remember the leaves of the value just stored at values[index]. */
static void cff_store_leaves(struct cff_slot *s, int index,
                             const int64_t *leaves) {
  if (s->num_leaves > 1 && s->leaf_values && leaves)
    memcpy(s->leaf_values + (size_t)index * s->num_leaves, leaves,
           (size_t)s->num_leaves * sizeof(int64_t));
}

static void cff_dump_overrides(void) {
  int any = 0;
  for (size_t i = 0; i < cff_num_overrides; ++i)
    any |= cff_overrides[i].called;
  if (!any)
    return;
  char path[4096];
  cff_path(path, sizeof(path), "cff_override", ".tsv");
  FILE *out = fopen(path, "w");
  if (!out) {
    fprintf(stderr, "cff_runtime: cannot write %s\n", path);
    return;
  }
  cff_lock();
  for (size_t i = 0; i < cff_num_overrides; ++i) {
    const struct cff_override_entry *e = &cff_overrides[i];
    if (!e->called)
      continue;
    if (e->any)
      fprintf(out, "%s\t*", e->name);
    else
      fprintf(out, "%s\t%lld", e->name, (long long)e->from);
    fprintf(out, "\t%lld\t%llu\t%llu\t%llu\n", (long long)e->to,
            (unsigned long long)e->nth, (unsigned long long)e->matched,
            (unsigned long long)e->applied);
  }
  cff_unlock();
  fclose(out);
}

/* Called by the fast path, after recording, for every return of a function
   whose slot->override is set; returns the (masked) value to return. */
int64_t __cff_override(struct cff_slot *s, int64_t value) {
  int64_t result = value;
  cff_lock();
  const char *name = cff_overrides[s->override - 1].name;
  for (size_t i = s->override - 1; i < cff_num_overrides; ++i) {
    struct cff_override_entry *e = &cff_overrides[i];
    if (e->name != name && strcmp(e->name, name))
      continue;
    if (!e->any && e->from != value)
      continue;
    ++e->matched;
    if (!e->nth || e->matched == e->nth) {
      ++e->applied;
      result = e->to;
    }
    break; /* the first matching line wins */
  }
  cff_unlock();
  return result;
}

void __cff_record_slow_v3(struct cff_slot *s, int64_t value,
                       const int64_t *leaves) {
  cff_lock();
  if (!cff_initialized) {
    const char *ov = getenv("CFF_OVERRIDE");
    if (ov && *ov) {
      if (!cff_load_overrides(ov)) {
        fprintf(stderr, "cff_runtime: cannot read CFF_OVERRIDE file %s or "
                        "it is malformed; aborting\n", ov);
        abort();
      }
      atexit(cff_dump_overrides);
    }
    const char *env = getenv("CFF_ENABLE");
    cff_enabled = (env && strcmp(env, "1") == 0) ||
                  access("instrument_flag.txt", F_OK) == 0;
    env = getenv("CFF_SELECT");
    if (cff_enabled && env && *env &&
        !cff_load_name_set(&cff_select_set, env)) {
      fprintf(stderr, "cff_runtime: cannot read CFF_SELECT file %s; "
                      "tracing disabled\n", env);
      cff_enabled = 0;
    }
    env = getenv("CFF_MASK");
    if ((cff_enabled || cff_num_overrides) && env && *env &&
        !cff_load_masks(env)) {
      if (cff_num_overrides) {
        /* Overrides compare masked values: without masks they would
           silently not match. */
        fprintf(stderr, "cff_runtime: cannot read CFF_MASK file %s; "
                        "aborting\n", env);
        abort();
      }
      fprintf(stderr, "cff_runtime: cannot read CFF_MASK file %s; "
                      "tracing disabled\n", env);
      cff_enabled = 0;
    }
    env = getenv("CFF_WIDE");
    if (cff_enabled && env && *env && !cff_load_name_set(&cff_wide_set, env)) {
      fprintf(stderr, "cff_runtime: cannot read CFF_WIDE file %s; "
                      "tracing disabled\n", env);
      cff_enabled = 0;
    }
    env = getenv("CFF_WIDE_MAX");
    if (env && *env) {
      char *end;
      unsigned long long max = strtoull(env, &end, 0);
      if (*end || !max)
        fprintf(stderr, "cff_runtime: ignoring CFF_WIDE_MAX=%s\n", env);
      else
        cff_wide_max = (size_t)max;
    }
    if (cff_enabled) {
      atexit(cff_dump);
      env = getenv("CFF_SEQUENCE");
      if (env && strcmp(env, "1") == 0) {
        char path[4096];
        cff_path(path, sizeof(path), "cff_seq", ".bin");
        cff_seq_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        __cff_sequence_mode = cff_seq_fd >= 0;
      }
    }
    cff_initialized = 1;
  }
  if (s->state == CFF_UNSEEN && cff_num_overrides) {
    s->override = cff_find_override(s);
    if (s->override) {
      cff_overrides[s->override - 1].called = 1;
      cff_apply_masks(s); /* also when tracing is off */
    }
  }
  if (!cff_enabled) {
    s->state = CFF_DISABLED;
  } else if (s->state == CFF_DISABLED) {
    /* Only reachable through a racing call: nothing to record. */
  } else if (s->state == CFF_UNSEEN && !cff_selected(s->name)) {
    s->state = CFF_DISABLED;
  } else if (s->state == CFF_UNSEEN) {
    if (s->num_leaves > CFF_MAX_LEAVES)
      s->num_leaves = CFF_MAX_LEAVES; /* not produced by the pass */
    int64_t masked[CFF_MAX_LEAVES];
    cff_apply_masks(s);
    /* The fast path used the default masks for this first value. */
    if (s->num_leaves > 1 && leaves) {
      for (int i = 0; i < s->num_leaves; ++i)
        masked[i] = leaves[i] & (int64_t)s->masks[i];
      leaves = masked;
      value = cff_leaf_hash(masked, s->num_leaves);
      s->leaf_values =
          malloc((size_t)CFF_MAX_VALUES * s->num_leaves * sizeof(int64_t));
    } else {
      value &= (int64_t)s->masks[0];
    }
    s->first = value;
    s->values[0] = value;
    cff_store_leaves(s, 0, leaves);
    s->num_values = 1;
    s->id = cff_next_id++;
    s->next = cff_slots;
    cff_slots = s;
    s->state = CFF_CONSTANT;
    s->reserved = 0;
    long pos = cff_wide_pos(s->name);
    if (pos >= 0 && !cff_wide_start(s, pos))
      fprintf(stderr, "cff_runtime: cannot track %s wide; it keeps the "
                      "summary\n", s->name);
  } else if (s->reserved > 0 && s->state != CFF_DONE && value != s->first) {
    /* Wide: count every value; not DONE until the function's table
       saturates, so the fast path keeps calling for values other than the
       first. values[] keeps the first 8 for the summary line, num_values
       counts values new to the function. */
    if (cff_wide_record(cff_members[s->reserved - 1], value, leaves)) {
      if (s->num_values < CFF_MAX_VALUES) {
        cff_store_leaves(s, s->num_values, leaves);
        s->values[s->num_values] = value;
      }
      ++s->num_values;
      s->state = CFF_VARIED;
    }
  } else if (s->state != CFF_DONE && value != s->first) {
    int known = 0;
    for (int i = 1; i < s->num_values; ++i)
      if (s->values[i] == value) {
        known = 1;
        break;
      }
    if (!known) {
      if (s->num_values < CFF_MAX_VALUES) {
        cff_store_leaves(s, s->num_values, leaves);
        s->values[s->num_values++] = value;
        s->state = CFF_VARIED;
      } else {
        s->num_values = CFF_MAX_VALUES + 1;
        s->state = CFF_DONE;
      }
    }
  }
  if (__cff_sequence_mode && s->state != CFF_UNSEEN &&
      s->state != CFF_DISABLED)
    cff_record_sequence(s, value);
  cff_unlock();
}
