/* mtest7.c - value flags (MDB_VALUE_*) test */
/*
 * Exercises put/get/cursor access to the per-item value flags: node splits,
 * overflow pages, in-place overwrites, MDB_CURRENT, MDB_RESERVE, child
 * transactions, compacting copy and reopen.
 *
 * Usage: mtest7 [directory]    (the directory must exist and be empty)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lmdb.h"
#include "midl.h"

#define E(expr) CHECK((rc = (expr)) == MDB_SUCCESS, #expr)
#define EXPECT(err, expr) CHECK((rc = (expr)) == (err), #expr)
#define CHECK(test, msg) ((test) ? (void)0 : ((void)fprintf(stderr, \
	"%s:%d: %s: %s\n", __FILE__, __LINE__, msg, mdb_strerror(rc)), abort()))
#define REQUIRE(test) CHECK((test), #test)

#define NKEYS		3000
#define BIGSIZE		(64 * 1024)

static unsigned int
FlagsFor(int i)
{
	/* A mix of every bit position, including none. */
	return ((unsigned int)(i * 2654435761u)) & MDB_VALUE_FLAGMASK;
}

static void
MakeKey(int i, char *buf, MDB_val *key)
{
	snprintf(buf, 32, "key-%06d", i);
	key->mv_data = buf;
	key->mv_size = strlen(buf);
}

static void
VerifyAll(MDB_env *env, MDB_dbi dbi, int count, unsigned int (*expected)(int))
{
	MDB_txn *txn;
	MDB_cursor *cur;
	MDB_val key, data;
	char kbuf[32];
	unsigned int vflags;
	int rc, i;

	E(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));

	for (i = 0; i < count; i++) {
		MakeKey(i, kbuf, &key);
		E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
		REQUIRE(vflags == expected(i));
	}

	E(mdb_cursor_open(txn, dbi, &cur));
	i = 0;
	while ((rc = mdb_cursor_get(cur, &key, &data, MDB_NEXT)) == MDB_SUCCESS) {
		E(mdb_cursor_valueflags(cur, &vflags));
		REQUIRE(vflags == expected(i));
		i++;
	}
	REQUIRE(rc == MDB_NOTFOUND);
	REQUIRE(i == count);
	/* After the last item, the cursor answers like MDB_GET_CURRENT. */
	{
		int rcc = mdb_cursor_get(cur, &key, &data, MDB_GET_CURRENT);
		rc = mdb_cursor_valueflags(cur, &vflags);
		REQUIRE(rc == rcc);
	}
	/* A cursor moved before the first item or never positioned has none. */
	mdb_cursor_close(cur);
	E(mdb_cursor_open(txn, dbi, &cur));
	EXPECT(MDB_ERR_INVALID_PARAMETER, mdb_cursor_valueflags(cur, &vflags));
	REQUIRE(vflags == 0);
	mdb_cursor_close(cur);
	mdb_txn_abort(txn);
}

static unsigned int
ExpectedAfterFlip(int i)
{
	return (i & 1) ? FlagsFor(i + 1) : FlagsFor(i);
}

static void
Test(const char *dir)
{
	MDB_env *env;
	MDB_dbi dbi, dupdbi;
	MDB_txn *txn, *child;
	MDB_cursor *cur;
	MDB_val key, data;
	char kbuf[32];
	char val[64];
	char *big;
	unsigned int vflags;
	int rc = 0, i;

	big = (char *)malloc(BIGSIZE * 2);
	REQUIRE(big != NULL);
	memset(big, 'x', BIGSIZE * 2);

	E(mdb_env_create(&env));
	E(mdb_env_set_maxdbs(env, 4));
	E(mdb_env_set_mapsize(env, 64 * 1024 * 1024));
	E(mdb_env_open(env, dir, 0, 0664));

	/* Insert enough items to force many page splits. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	E(mdb_dbi_open(txn, "plain", MDB_CREATE, &dbi));
	E(mdb_dbi_open(txn, "dups", MDB_CREATE | MDB_DUPSORT, &dupdbi));
	for (i = 0; i < NKEYS; i++) {
		MakeKey(i, kbuf, &key);
		snprintf(val, sizeof(val), "value %d", i);
		data.mv_data = val;
		data.mv_size = strlen(val);
		E(mdb_put_ex(txn, dbi, &key, &data, 0, FlagsFor(i)));
	}
	E(mdb_txn_commit(txn));
	VerifyAll(env, dbi, NKEYS, FlagsFor);

	/* mdb_put without flags stores zero. Plain mdb_get still works. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	MakeKey(NKEYS, kbuf, &key);
	data.mv_data = (void *)"plain";
	data.mv_size = 5;
	E(mdb_put(txn, dbi, &key, &data, 0));
	E(mdb_get(txn, dbi, &key, &data));
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == 0);
	E(mdb_del(txn, dbi, &key, NULL));
	E(mdb_txn_commit(txn));

	/* Overwrite with the same size, flags change (in-place path). */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	for (i = 1; i < NKEYS; i += 2) {
		MakeKey(i, kbuf, &key);
		snprintf(val, sizeof(val), "value %d", i);	/* same size as before */
		data.mv_data = val;
		data.mv_size = strlen(val);
		E(mdb_put_ex(txn, dbi, &key, &data, 0, FlagsFor(i + 1)));
	}
	E(mdb_txn_commit(txn));
	VerifyAll(env, dbi, NKEYS, ExpectedAfterFlip);

	/* Restore through a cursor with MDB_CURRENT, different size. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	E(mdb_cursor_open(txn, dbi, &cur));
	i = 0;
	while ((rc = mdb_cursor_get(cur, &key, &data, MDB_NEXT)) == MDB_SUCCESS) {
		if (i & 1) {
			MDB_val nd, nk;
			/* The key returned by the cursor points into the page that
			 * the put is about to rewrite, so use a private copy. */
			MakeKey(i, kbuf, &nk);
			snprintf(val, sizeof(val), "a longer replacement value %d", i);
			nd.mv_data = val;
			nd.mv_size = strlen(val);
			E(mdb_cursor_put_ex(cur, &nk, &nd, MDB_CURRENT, FlagsFor(i)));
		}
		i++;
	}
	REQUIRE(rc == MDB_NOTFOUND);
	mdb_cursor_close(cur);
	E(mdb_txn_commit(txn));
	VerifyAll(env, dbi, NKEYS, FlagsFor);

	/* Overflow pages: insert, overwrite in place with a flag change, then
	 * with larger and smaller data. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	MakeKey(NKEYS + 1, kbuf, &key);
	data.mv_data = big;
	data.mv_size = BIGSIZE;
	E(mdb_put_ex(txn, dbi, &key, &data, 0, MDB_VALUE_COMPRESSED));
	E(mdb_txn_commit(txn));

	E(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == MDB_VALUE_COMPRESSED && data.mv_size == BIGSIZE);
	mdb_txn_abort(txn);

	E(mdb_txn_begin(env, NULL, 0, &txn));
	data.mv_data = big;
	data.mv_size = BIGSIZE;
	E(mdb_put_ex(txn, dbi, &key, &data, 0, MDB_VALUE_USERBIT11));	/* same size */
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == MDB_VALUE_USERBIT11 && data.mv_size == BIGSIZE);
	E(mdb_txn_commit(txn));

	E(mdb_txn_begin(env, NULL, 0, &txn));
	data.mv_data = big;
	data.mv_size = BIGSIZE * 2;
	E(mdb_put_ex(txn, dbi, &key, &data, 0, MDB_VALUE_USERBIT0));	/* larger */
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == MDB_VALUE_USERBIT0 && data.mv_size == BIGSIZE * 2);
	E(mdb_txn_commit(txn));

	E(mdb_txn_begin(env, NULL, 0, &txn));
	data.mv_data = big;
	data.mv_size = 100;
	E(mdb_put_ex(txn, dbi, &key, &data, 0, 0));	/* much smaller, flags cleared */
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == 0 && data.mv_size == 100);
	E(mdb_txn_commit(txn));

	/* An overflow item overwritten by a plain put loses its flags. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	data.mv_data = big;
	data.mv_size = BIGSIZE;
	E(mdb_put_ex(txn, dbi, &key, &data, 0, MDB_VALUE_FLAGMASK));
	E(mdb_put(txn, dbi, &key, &data, 0));
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == 0);
	E(mdb_del(txn, dbi, &key, NULL));
	E(mdb_txn_commit(txn));

	/* MDB_RESERVE keeps the flags. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	MakeKey(NKEYS + 2, kbuf, &key);
	data.mv_data = NULL;
	data.mv_size = 32;
	E(mdb_put_ex(txn, dbi, &key, &data, MDB_RESERVE, MDB_VALUE_COMPRESSED | MDB_VALUE_USERBIT5));
	memset(data.mv_data, 'r', 32);
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == (MDB_VALUE_COMPRESSED | MDB_VALUE_USERBIT5));
	E(mdb_del(txn, dbi, &key, NULL));
	E(mdb_txn_commit(txn));

	/* Child transaction: abort leaves flags alone, commit merges them. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	E(mdb_txn_begin(env, txn, 0, &child));
	MakeKey(10, kbuf, &key);
	snprintf(val, sizeof(val), "value %d", 10);
	data.mv_data = val;
	data.mv_size = strlen(val);
	E(mdb_put_ex(child, dbi, &key, &data, 0, MDB_VALUE_USERBIT7));
	mdb_txn_abort(child);
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == FlagsFor(10));
	E(mdb_txn_begin(env, txn, 0, &child));
	data.mv_data = val;
	data.mv_size = strlen(val);
	E(mdb_put_ex(child, dbi, &key, &data, 0, MDB_VALUE_USERBIT7));
	E(mdb_txn_commit(child));
	E(mdb_get_ex(txn, dbi, &key, &data, &vflags));
	REQUIRE(vflags == MDB_VALUE_USERBIT7);
	E(mdb_txn_commit(txn));

	/* Restore item 10 and verify the whole database again. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	MakeKey(10, kbuf, &key);
	snprintf(val, sizeof(val), "value %d", 10);
	data.mv_data = val;
	data.mv_size = strlen(val);
	E(mdb_put_ex(txn, dbi, &key, &data, 0, FlagsFor(10)));
	E(mdb_txn_commit(txn));
	VerifyAll(env, dbi, NKEYS, FlagsFor);

	/* Errors. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	MakeKey(0, kbuf, &key);
	data.mv_data = val;
	data.mv_size = 4;
	EXPECT(MDB_ERR_INVALID_PARAMETER, mdb_put_ex(txn, dbi, &key, &data, 0, 0x0001));
	EXPECT(MDB_ERR_INVALID_PARAMETER, mdb_put_ex(txn, dbi, &key, &data, 0, 0x0002));
	EXPECT(MDB_ERR_INVALID_PARAMETER, mdb_put_ex(txn, dbi, &key, &data, 0, 0x0004));
	EXPECT(MDB_ERR_INVALID_PARAMETER, mdb_put_ex(txn, dbi, &key, &data, 0, 0x10000));
	EXPECT(MDB_INCOMPATIBLE, mdb_put_ex(txn, dupdbi, &key, &data, 0, MDB_VALUE_COMPRESSED));
	EXPECT(MDB_INCOMPATIBLE, mdb_get_ex(txn, dupdbi, &key, &data, &vflags));
	E(mdb_put_ex(txn, dupdbi, &key, &data, 0, 0));	/* zero is allowed */
	E(mdb_put(txn, dupdbi, &key, &data, 0));
	E(mdb_cursor_open(txn, dupdbi, &cur));
	E(mdb_cursor_get(cur, &key, &data, MDB_FIRST));
	EXPECT(MDB_INCOMPATIBLE, mdb_cursor_valueflags(cur, &vflags));
	mdb_cursor_close(cur);
	E(mdb_cursor_open(txn, dbi, &cur));
	EXPECT(MDB_ERR_INVALID_PARAMETER, mdb_cursor_valueflags(cur, &vflags));
	EXPECT(MDB_ERR_INVALID_PARAMETER, mdb_cursor_valueflags(cur, NULL));
	mdb_cursor_close(cur);
	EXPECT(MDB_ERR_INVALID_PARAMETER, mdb_get_ex(txn, dbi, &key, NULL, &vflags));
	mdb_txn_abort(txn);

	/* A read-only transaction cannot write flags. */
	E(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn));
	EXPECT(MDB_ERR_ACCESS_DENIED, mdb_put_ex(txn, dbi, &key, &data, 0, MDB_VALUE_COMPRESSED));
	mdb_txn_abort(txn);

	/* Delete every other item: merges and rebalances keep the flags. */
	E(mdb_txn_begin(env, NULL, 0, &txn));
	for (i = 0; i < NKEYS; i += 2) {
		MakeKey(i, kbuf, &key);
		E(mdb_del(txn, dbi, &key, NULL));
	}
	E(mdb_txn_commit(txn));
	{
		MDB_txn *rtxn;
		unsigned int v;
		E(mdb_txn_begin(env, NULL, MDB_RDONLY, &rtxn));
		for (i = 1; i < NKEYS; i += 2) {
			MakeKey(i, kbuf, &key);
			E(mdb_get_ex(rtxn, dbi, &key, &data, &v));
			REQUIRE(v == FlagsFor(i));
		}
		mdb_txn_abort(rtxn);
	}

	/* Compacting copy and reopen. */
	{
		char path[512];
		MDB_env *env2;
		MDB_txn *rtxn;
		unsigned int v;

		snprintf(path, sizeof(path), "%s\\copy", dir);
		/* The caller creates the "copy" directory. */
		E(mdb_env_copy2(env, path, MDB_CP_COMPACT));
		E(mdb_env_create(&env2));
		E(mdb_env_set_maxdbs(env2, 4));
		E(mdb_env_open(env2, path, MDB_RDONLY, 0664));
		E(mdb_txn_begin(env2, NULL, MDB_RDONLY, &rtxn));
		E(mdb_dbi_open(rtxn, "plain", 0, &dbi));
		for (i = 1; i < NKEYS; i += 2) {
			MakeKey(i, kbuf, &key);
			E(mdb_get_ex(rtxn, dbi, &key, &data, &v));
			REQUIRE(v == FlagsFor(i));
		}
		mdb_txn_abort(rtxn);
		mdb_env_close(env2);
	}

	mdb_env_close(env);
	free(big);
}

int
main(int argc, char *argv[])
{
	Test(argc > 1 ? argv[1] : "./testdb");
	printf("mtest7: ok\n");
	return 0;
}
