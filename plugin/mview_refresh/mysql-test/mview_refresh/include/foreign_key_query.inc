# $q: the query of view v$i of foreign_key_join.test
if ($i == 1)
{
  --let $q= SELECT * FROM c
}
if ($i == 2)
{
  --let $q= SELECT p_id, COUNT(*) AS n, SUM(w) AS s, MIN(w) AS m FROM c GROUP BY p_id
}
if ($i == 3)
{
  --let $q= SELECT COUNT(*) AS n FROM c
}
if ($i == 4)
{
  --let $q= SELECT p.id, p.g_id, c.id AS cid, c.w FROM p LEFT JOIN c ON c.p_id = p.id
}
if ($i == 5)
{
  --let $q= SELECT c.id, p.v FROM c JOIN p ON c.p_id = p.id WHERE p.v < 4
}
if ($i == 6)
{
  --let $q= SELECT p.v, COUNT(*) AS n, SUM(c.w) AS s FROM c JOIN p ON c.p_id = p.id GROUP BY p.v
}
if ($i == 7)
{
  --let $q= SELECT x.id, c.id AS cid FROM x LEFT JOIN c ON c.p_id = x.id WHERE COALESCE(c.w, 0) < 3
}
if ($i == 8)
{
  --let $q= SELECT id, w FROM s WHERE p_id IS NULL
}
if ($i == 9)
{
  --let $q= SELECT p_id, COUNT(*) AS n FROM s GROUP BY p_id
}
if ($i == 10)
{
  --let $q= SELECT w, COUNT(*) AS n FROM s GROUP BY w
}
if ($i == 11)
{
  --let $q= SELECT pc, w FROM u
}
if ($i == 12)
{
  --let $q= SELECT pc, SUM(w) AS s FROM u GROUP BY pc
}
if ($i == 13)
{
  --let $q= SELECT id, w FROM t
}
if ($i == 14)
{
  --let $q= SELECT w, COUNT(*) AS n FROM t GROUP BY w
}
if ($i == 15)
{
  --let $q= WITH y AS (SELECT p_id, SUM(w) AS s FROM c GROUP BY p_id) SELECT p.id, y.s FROM p LEFT JOIN y ON y.p_id = p.id
}
if ($i == 16)
{
  --let $q= SELECT test.c.w, COUNT(*) AS n FROM test.c GROUP BY test.c.w
}
if ($i == 17)
{
  --let $q= SELECT id, w FROM l
}
if ($i == 18)
{
  --let $q= SELECT w, COUNT(*) AS n FROM l GROUP BY w
}
if ($i == 19)
{
  --let $q= SELECT t.w, COUNT(*) AS n, SUM(l.id) AS s FROM l JOIN t ON l.t_id = t.id GROUP BY t.w
}
if ($i == 20)
{
  --let $q= SELECT id, w FROM b
}
if ($i == 21)
{
  --let $q= SELECT w, COUNT(*) AS n FROM b GROUP BY w
}
if ($i == 22)
{
  --let $q= SELECT x.id, t.id AS tid FROM x JOIN t ON t.w = x.k
}
