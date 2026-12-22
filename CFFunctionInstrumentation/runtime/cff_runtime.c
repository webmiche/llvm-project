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
 *       __cff_record_slow_v2(slot, value, leaves);   (leaves: NULL for one leaf)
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
 * carries its version (__cff_record_slow_v2: leaves and masks), so linking a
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
  int32_t reserved;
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

/* Run-time selection: open-addressing set of 64-bit FNV-1a name hashes. */
static uint64_t *cff_select_table; /* NULL: no selection, record everything */
static size_t cff_select_mask;

static uint64_t cff_hash(const char *s, size_t n) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < n; ++i) {
    h ^= (unsigned char)s[i];
    h *= 1099511628211ULL;
  }
  return h ? h : 1; /* 0 marks an empty table entry */
}

static void cff_select_insert(uint64_t h) {
  size_t i = h & cff_select_mask;
  while (cff_select_table[i] && cff_select_table[i] != h)
    i = (i + 1) & cff_select_mask;
  cff_select_table[i] = h;
}

static int cff_selected(const char *name) {
  if (!cff_select_table)
    return 1;
  size_t n = strcspn(name, "\t"); /* slot names are "<function>\t<module>" */
  uint64_t h = cff_hash(name, n);
  for (size_t i = h & cff_select_mask; cff_select_table[i];
       i = (i + 1) & cff_select_mask)
    if (cff_select_table[i] == h)
      return 1;
  return 0;
}

/* Load the CFF_SELECT file. Returns 0 if it cannot be read. */
static int cff_load_selection(const char *path) {
  FILE *in = fopen(path, "r");
  if (!in)
    return 0;
  size_t lines = 0;
  for (int c; (c = getc(in)) != EOF;)
    lines += c == '\n';
  size_t size = 16;
  while (size < 2 * (lines + 1))
    size *= 2;
  cff_select_table = calloc(size, sizeof(uint64_t));
  if (!cff_select_table) {
    fclose(in);
    return 0;
  }
  cff_select_mask = size - 1;
  rewind(in);
  char *line = NULL;
  size_t cap = 0;
  ssize_t len;
  while ((len = getline(&line, &cap, in)) > 0) {
    size_t start = strspn(line, " \t");
    size_t n = strcspn(line + start, " \t\r\n");
    if (n && line[start] != '#')
      cff_select_insert(cff_hash(line + start, n));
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

/* Sequence mode state. */
#define CFF_BUF_SIZE (1 << 20)
static unsigned char cff_buf[CFF_BUF_SIZE];
static size_t cff_buf_len;
static int cff_seq_fd = -1;
static int64_t cff_last_id = -1, cff_last_value;
static uint64_t cff_last_repeat;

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
  cff_unlock();
  fclose(out);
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

void __cff_record_slow_v2(struct cff_slot *s, int64_t value,
                       const int64_t *leaves) {
  cff_lock();
  if (!cff_initialized) {
    const char *env = getenv("CFF_ENABLE");
    cff_enabled = (env && strcmp(env, "1") == 0) ||
                  access("instrument_flag.txt", F_OK) == 0;
    env = getenv("CFF_SELECT");
    if (cff_enabled && env && *env && !cff_load_selection(env)) {
      fprintf(stderr, "cff_runtime: cannot read CFF_SELECT file %s; "
                      "tracing disabled\n", env);
      cff_enabled = 0;
    }
    env = getenv("CFF_MASK");
    if (cff_enabled && env && *env && !cff_load_masks(env)) {
      fprintf(stderr, "cff_runtime: cannot read CFF_MASK file %s; "
                      "tracing disabled\n", env);
      cff_enabled = 0;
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
