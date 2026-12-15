# Turn a build or test log into a table of errors

Use this to sort, count or filter the errors of a long log.

## Install

```sql
INSTALL duck_hunt FROM community;
LOAD duck_hunt;
```

## Make the input

```bash
cat > build.log <<'EOF'
gcc -c -o util.o util.c
util.c: In function 'parse':
util.c:12:5: error: 'count' undeclared (first use in this function)
util.c:20:10: warning: unused variable 'tmp' [-Wunused-variable]
make: *** [Makefile:8: util.o] Error 1
EOF
cat > test.log <<'EOF'
tests/test_cart.py .F.                                                   [100%]

=================================== FAILURES ===================================
_________________________________ test_total ___________________________________

    def test_total():
>       assert total([1, 2]) == 4
E       assert 3 == 4

tests/test_cart.py:8: AssertionError
=========================== short test summary info ============================
FAILED tests/test_cart.py::test_total - assert 3 == 4
========================= 1 failed, 2 passed in 0.12s ==========================
EOF
```

## Query

```sql
SELECT log_file, tool_name, severity, ref_file, ref_line, test_name, message
FROM read_duck_hunt_log('*.log')
ORDER BY log_file, ref_line;
```

## Output

```text
┌───────────┬───────────┬──────────┬────────────────────┬──────────┬────────────┬─────────────────────────────────────────────────┐
│ log_file  │ tool_name │ severity │      ref_file      │ ref_line │ test_name  │                     message                     │
├───────────┼───────────┼──────────┼────────────────────┼──────────┼────────────┼─────────────────────────────────────────────────┤
│ build.log │ compiler  │ error    │ util.c             │ 12       │            │ 'count' undeclared (first use in this function) │
│ build.log │ compiler  │ warning  │ util.c             │ 20       │            │ unused variable 'tmp'                           │
│ test.log  │ pytest    │ error    │ tests/test_cart.py │ 8        │ test_total │ assert 3 == 4                                   │
└───────────┴───────────┴──────────┴────────────────────┴──────────┴────────────┴─────────────────────────────────────────────────┘
```

## Notes and limits

- The format of each file is detected. `duck_hunt_formats()` lists the formats, and you can name one as the second argument.
- The `make` line in `build.log` gives no row here.

Combines with: `read_lines`, to show the source lines at each `ref_file` and `ref_line` (not tested on this page).

Tested on DuckDB 2.0.1, duck_hunt 1.14.0 (community builds).
