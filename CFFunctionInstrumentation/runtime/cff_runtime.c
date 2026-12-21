/*
 * Runtime for CFFunctionInstrumentationPass (summary tracing).
 *
 * The pass gives every instrumented function a slot (struct cff_slot, laid
 * out identically in CFFunctionInstrumentation.cpp) and inserts an inline
 * fast path before each return:
 *
 *     slot->calls++;
 *     if (slot->state != CFF_DONE &&
 *         (slot->state == CFF_UNSEEN || value != slot->first))
 *       __cff_record_slow(slot, value);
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
 * Output format, one tab-separated line per function:
 *     <function> <module> <calls> <status> <num values> <v1,v2,...>
 * status is "constant", "varied", or "overflow" (more than CFF_MAX_VALUES
 * distinct values; only the first CFF_MAX_VALUES are listed).
 *
 * Build: cc -O2 -fPIC -c cff_runtime.c -o cff_runtime.o
 * Must not itself be compiled with the instrumenting clang.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CFF_MAX_VALUES 8

enum {
  CFF_UNSEEN = 0,   /* never called */
  CFF_CONSTANT = 1, /* only ever returned `first` */
  CFF_VARIED = 2,   /* returned 2..CFF_MAX_VALUES distinct values */
  CFF_DONE = 3      /* overflowed, or tracing disabled: fast path skips */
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
};

static struct cff_slot *cff_slots; /* every slot that was called */
static int cff_initialized;
static int cff_enabled;
static volatile int cff_lock_word;

static void cff_lock(void) {
  while (__atomic_exchange_n(&cff_lock_word, 1, __ATOMIC_ACQUIRE))
    while (__atomic_load_n(&cff_lock_word, __ATOMIC_RELAXED))
      ;
}

static void cff_unlock(void) {
  __atomic_store_n(&cff_lock_word, 0, __ATOMIC_RELEASE);
}

static void cff_dump(void) {
  if (!cff_enabled || !cff_slots)
    return;
  const char *dir = getenv("CFF_OUTPUT_DIR");
  char path[4096];
  snprintf(path, sizeof(path), "%s/cff_summary_%d.txt",
           dir && *dir ? dir : ".", (int)getpid());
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
    for (int i = 0; i < n; ++i)
      fprintf(out, i ? ",%lld" : "%lld", (long long)s->values[i]);
    fputc('\n', out);
  }
  cff_unlock();
  fclose(out);
}

/* Flush the summary explicitly, for processes that leave via _exit(). */
void __cff_dump(void) { cff_dump(); }

void __cff_record_slow(struct cff_slot *s, int64_t value) {
  cff_lock();
  if (!cff_initialized) {
    const char *env = getenv("CFF_ENABLE");
    cff_enabled = (env && strcmp(env, "1") == 0) ||
                  access("instrument_flag.txt", F_OK) == 0;
    if (cff_enabled)
      atexit(cff_dump);
    cff_initialized = 1;
  }
  if (!cff_enabled) {
    s->state = CFF_DONE;
  } else if (s->state == CFF_UNSEEN) {
    s->first = value;
    s->values[0] = value;
    s->num_values = 1;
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
        s->values[s->num_values++] = value;
        s->state = CFF_VARIED;
      } else {
        s->num_values = CFF_MAX_VALUES + 1;
        s->state = CFF_DONE;
      }
    }
  }
  cff_unlock();
}
