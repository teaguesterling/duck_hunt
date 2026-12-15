# Compare the test failures of two CI runs

Use this to see which failures are new and which are fixed.

## Install

```sql
INSTALL duck_hunt FROM community;
LOAD duck_hunt;
INSTALL duck_tails FROM community;
LOAD duck_tails;
```

## Make the input

```bash
git init -q -b main shop
cd shop
git config user.name Ana && git config user.email ana@example.com
save() { git add -A && GIT_AUTHOR_DATE="$1T12:00:00Z" GIT_COMMITTER_DATE="$1T12:00:00Z" git commit -qm "$2"; }
cat > test.log <<'EOF'
=========================== short test summary info ============================
FAILED tests/test_cart.py::test_total - assert 3 == 4
FAILED tests/test_cart.py::test_tax - assert 1.2 == 1.0
========================= 2 failed, 5 passed in 0.20s ==========================
EOF
save 2026-01-05 "run 1"
git tag run1
cat > test.log <<'EOF'
=========================== short test summary info ============================
FAILED tests/test_cart.py::test_total - assert 3 == 4
FAILED tests/test_name.py::test_trim - assert ' a' == 'a'
========================= 2 failed, 5 passed in 0.19s ==========================
EOF
save 2026-01-06 "run 2"
git tag run2
cd ..
```

## Query

```sql
SELECT coalesce(a.test_name, b.test_name) AS test,
       CASE WHEN a.test_name IS NULL THEN 'new'
            WHEN b.test_name IS NULL THEN 'fixed'
            ELSE 'still fails' END AS state,
       coalesce(b.message, a.message) AS message
FROM read_duck_hunt_log('git://shop/test.log@run1', 'pytest_text') a
FULL JOIN read_duck_hunt_log('git://shop/test.log@run2', 'pytest_text') b
  ON a.ref_file = b.ref_file AND a.test_name = b.test_name
ORDER BY state, test;
```

## Output

```text
┌────────────┬─────────────┬────────────────────┐
│    test    │    state    │      message       │
├────────────┼─────────────┼────────────────────┤
│ test_tax   │ fixed       │ assert 1.2 == 1.0  │
│ test_trim  │ new         │ assert ' a' == 'a' │
│ test_total │ still fails │ assert 3 == 4      │
└────────────┴─────────────┴────────────────────┘
```

## Notes and limits

- With `duck_tails` loaded, `read_duck_hunt_log` reads a `git://` path. For two plain files, give their paths instead.
- A test is matched by its file and its name.

Combines with: `duck_tails`, which reads each log at its tag.

Tested on DuckDB 2.0.1, duck_hunt 1.14.0, duck_tails 1.9.0 (community builds).
