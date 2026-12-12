/*  Hash table behaviour under allocation failure.
 *
 *  Replaces malloc / calloc / realloc / free for the whole process
 *  (glibc supports this; see "Replacing malloc" in the glibc manual).
 *  The replacements forward to glibc's __libc_* functions, but when
 *  armed they fail exactly one allocation: the N-th after arming.  The
 *  number of live allocations is tracked to detect leaks.
 *
 *  For insert(), insert_or_assign() and find_or_insert(), into tables
 *  of every size up to past the second growth, it fails each
 *  allocation the call makes in turn and checks that:
 *
 *  - the failure is reported through err as csnip_err_NOMEM;
 *  - the table is unchanged: same size, and every entry still found;
 *  - nothing leaked.
 *
 *  Growing a table allocates two arrays; failing the second used to
 *  leak the first.
 *
 *  Linux / glibc only; see CMakeLists.txt.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#include <csnip/cext.h>
#include <csnip/err.h>
#include <csnip/lphash_table.h>

/* Allocator replacement */

extern void* __libc_malloc(size_t size);
extern void* __libc_calloc(size_t nmemb, size_t size);
extern void* __libc_realloc(void* ptr, size_t size);
extern void __libc_free(void* ptr);

static long armedCountdown;	/* 0: disarmed */
static bool fired;		/* the armed failure was reached */
static long liveAllocs;		/* blocks handed out and not yet freed */

static bool should_fail(void)
{
	if (armedCountdown == 0)
		return false;
	if (--armedCountdown != 0)
		return false;
	fired = true;
	return true;
}

void* malloc(size_t size)
{
	if (should_fail()) {
		errno = ENOMEM;
		return NULL;
	}
	void* p = __libc_malloc(size);
	if (p != NULL)
		++liveAllocs;
	return p;
}

void* calloc(size_t nmemb, size_t size)
{
	if (should_fail()) {
		errno = ENOMEM;
		return NULL;
	}
	void* p = __libc_calloc(nmemb, size);
	if (p != NULL)
		++liveAllocs;
	return p;
}

void* realloc(void* ptr, size_t size)
{
	if (ptr != NULL && size == 0) {
		--liveAllocs;
		return __libc_realloc(ptr, size);
	}
	if (should_fail()) {
		errno = ENOMEM;
		return NULL;
	}
	void* p = __libc_realloc(ptr, size);
	if (p != NULL && ptr == NULL)
		++liveAllocs;
	return p;
}

void free(void* ptr)
{
	if (ptr != NULL)
		--liveAllocs;
	__libc_free(ptr);
}

/* Table under test */

typedef struct {
	int key;
	int val;
} item_t;

CSNIP_LPHASH_TABLE_DEF_TYPE(tbl_s, item_t)
typedef struct tbl_s tbl;

CSNIP_LPHASH_TABLE_DEF_FUNCS(csnip_cext_unused static, // scope
			tbl_,			// prefix
			int,			// keytype
			item_t,			// entrytype
			tbl,			// tbltype
			k1, k2, e,		// dummy vars
			k1,			// hash
			k1 == k2,		// is_match
			e.key)			// get_key

/* Enough entries to cross two growth points (capacities 8 and 16). */
#define MAX_SIZE	12

/* No call here makes anywhere near this many allocations. */
#define MAX_N		16

enum op { OP_INSERT, OP_INSERT_OR_ASSIGN, OP_FIND_OR_INSERT };

static const char* const op_name[] = {
	"insert", "insert_or_assign", "find_or_insert",
};

static int failures;

static void fail(const char* what, enum op op, int size, long n)
{
	fprintf(stderr, "FAIL: %s, %s into %d entries, N=%ld\n",
	  what, op_name[op], size, n);
	++failures;
}

/* A table with keys 0 .. size-1, value = key * 10. */
static tbl* make_table(int size)
{
	int err = 0;
	tbl* T = tbl_make(&err);
	if (T == NULL || err != 0) {
		fprintf(stderr, "setup: tbl_make() failed\n");
		exit(1);
	}
	for (int i = 0; i < size; ++i) {
		tbl_insert(T, &err, (item_t){ .key = i, .val = i * 10 });
		if (err != 0) {
			fprintf(stderr, "setup: tbl_insert() failed\n");
			exit(1);
		}
	}
	return T;
}

static bool table_intact(const tbl* T, int size)
{
	if (tbl_size(T) != (size_t)size)
		return false;
	for (int i = 0; i < size; ++i) {
		const item_t* E = tbl_find(T, i);
		if (E == NULL || E->val != i * 10)
			return false;
	}
	return true;
}

/* Add key @a size to a table of @a size entries; returns err. */
static int run_op(tbl* T, enum op op, int size)
{
	const item_t e = { .key = size, .val = size * 10 };
	int err = 0;
	switch (op) {
	case OP_INSERT:
		(void)tbl_insert(T, &err, e);
		break;
	case OP_INSERT_OR_ASSIGN:
		(void)tbl_insert_or_assign(T, &err, e, NULL);
		break;
	case OP_FIND_OR_INSERT:
		(void)tbl_find_or_insert(T, &err, e);
		break;
	}
	return err;
}

static void test_op(enum op op, int size)
{
	long n;
	for (n = 1; n <= MAX_N; ++n) {
		const long live0 = liveAllocs;
		tbl* T = make_table(size);

		fired = false;
		armedCountdown = n;
		const int err = run_op(T, op, size);
		armedCountdown = 0;

		if (fired) {
			if (err != csnip_err_NOMEM)
				fail("failure not reported", op, size, n);
			if (!table_intact(T, size))
				fail("table changed", op, size, n);
		} else {
			if (err != 0)
				fail("error without a failure", op, size, n);
			if (!table_intact(T, size + 1))
				fail("entry not added", op, size, n);
		}

		tbl_free(T);
		if (liveAllocs != live0) {
			fprintf(stderr, "FAIL: %ld allocation(s) leaked, "
			  "%s into %d entries, N=%ld\n",
			  liveAllocs - live0, op_name[op], size, n);
			++failures;
		}
		if (!fired)
			break;
	}
	if (n > MAX_N)
		fail("still failing", op, size, n);
}

int main(void)
{
	for (enum op op = OP_INSERT; op <= OP_FIND_OR_INSERT; ++op) {
		for (int size = 0; size <= MAX_SIZE; ++size)
			test_op(op, size);
	}

	if (failures > 0) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	puts("OK");
	return 0;
}
