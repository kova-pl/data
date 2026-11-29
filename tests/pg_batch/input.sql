CREATE TABLE pg_batch_input (
    id bigint PRIMARY KEY,
    flag boolean,
    ratio double precision,
    amount numeric(38, 3),
    stamp timestamp,
    label text,
    data bytea
);

INSERT INTO pg_batch_input
SELECT i,
       CASE WHEN i % 9 <> 0 THEN i % 2 = 0 END,
       CASE WHEN i % 13 = 0 THEN NULL
            WHEN i = 1 THEN '-0'::double precision
            WHEN i = 2 THEN 'NaN'::double precision
            WHEN i = 3 THEN 'Infinity'::double precision
            ELSE -i::double precision / 32 END,
       CASE WHEN i % 17 = 0 THEN NULL
            WHEN i = 1 THEN -99999999999999999999999999999999999.999::numeric
            WHEN i = 2 THEN 99999999999999999999999999999999999.999::numeric
            ELSE (i - 50000) * 0.001::numeric END,
       CASE WHEN i % 19 <> 0 THEN
            timestamp '1970-01-01' + (i - 50000) * interval '1 microsecond' END,
       CASE WHEN i % 23 = 0 THEN NULL
            WHEN i % 7 = 0 THEN ''
            WHEN i % 5 = 0 THEN '短'
            ELSE repeat('éβz', 10) || i::text END,
       CASE WHEN i % 29 = 0 THEN NULL
            WHEN i % 7 = 0 THEN ''::bytea
            WHEN i % 5 = 0 THEN decode('00ff', 'hex')
            ELSE decode(repeat('80ff000102', 10), 'hex') END
FROM generate_series(1, 100000) AS i;

ANALYZE pg_batch_input;
