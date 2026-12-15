# Find the errors in a CI log and the step of each one

Use this on a downloaded GitHub Actions log.

## Install

```sql
INSTALL duck_hunt FROM community;
LOAD duck_hunt;
```

## Make the input

```bash
cat > ci.log <<'EOF'
2026-03-02T12:00:00.0000000Z ##[group]Run actions/checkout@v4
2026-03-02T12:00:01.0000000Z with:
2026-03-02T12:00:02.0000000Z ##[endgroup]
2026-03-02T12:00:03.0000000Z ##[group]Run make build
2026-03-02T12:00:03.0000000Z make build
2026-03-02T12:00:03.0000000Z ##[endgroup]
2026-03-02T12:00:04.0000000Z util.c:20:10: warning: unused variable 'tmp' [-Wunused-variable]
2026-03-02T12:00:05.0000000Z ##[group]Run make test
2026-03-02T12:00:05.0000000Z make test
2026-03-02T12:00:05.0000000Z ##[endgroup]
2026-03-02T12:00:06.0000000Z FAILED tests/test_cart.py::test_total - assert 3 == 4
2026-03-02T12:00:07.0000000Z ##[error]Process completed with exit code 2.
EOF
```

## Query

```sql
-- Remove the time stamp from the start of each line.
SET VARIABLE log = (
  SELECT regexp_replace(content, '(?m)^[0-9-]+T[0-9:.]+Z ', '', 'g') FROM read_text('ci.log')
);

-- One row for each line, with the step that it belongs to.
CREATE VIEW steps AS
WITH lines AS (
  SELECT unnest(range(1, len(l) + 1)) AS line, unnest(l) AS text
  FROM (SELECT string_split(getvariable('log'), chr(10)) AS l)
)
SELECT line,
       last_value(CASE WHEN starts_with(text, '##[group]') THEN substr(text, 10) END IGNORE NULLS)
         OVER (ORDER BY line) AS step
FROM lines;

-- A log can hold the output of several tools. Parse it once for each format.
SELECT s.step, e.tool_name, e.severity, e.ref_file, e.message
FROM (
  FROM parse_duck_hunt_log(getvariable('log'), 'gcc_text')
  UNION ALL BY NAME
  FROM parse_duck_hunt_log(getvariable('log'), 'pytest_text')
) e
JOIN steps s ON s.line = e.log_line_start
ORDER BY e.log_line_start;
```

## Output

```text
┌────────────────┬───────────┬──────────┬────────────────────┬───────────────────────┐
│      step      │ tool_name │ severity │      ref_file      │        message        │
├────────────────┼───────────┼──────────┼────────────────────┼───────────────────────┤
│ Run make build │ compiler  │ warning  │ util.c             │ unused variable 'tmp' │
│ Run make test  │ pytest    │ error    │ tests/test_cart.py │ assert 3 == 4         │
└────────────────┴───────────┴──────────┴────────────────────┴───────────────────────┘
```

## Notes and limits

- With the time stamps in place, version 1.14.0 reads a time stamp as the file name of a compiler message. Remove them first.
- In version 1.14.0, `read_duck_hunt_workflow_log` puts the output after `##[endgroup]` under `Job Level`, not under its step. That is why this recipe finds the step itself.
- A step here starts at its `##[group]` line and ends at the next one.

Combines with: `read_lines`, to show the log lines around each error (not tested on this page).

Tested on DuckDB 2.0.1, duck_hunt 1.14.0 (community builds).
