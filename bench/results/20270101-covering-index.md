# A covering index for a secondary range, 2027-01-01

- **Question:** does `INCLUDE (n, filler)` on the index of `k1`
  pay for itself ([`ROWSTORE_IMPROVEMENT.md`](../../sm/ROWSTORE_IMPROVEMENT.md))?
- **Code:** release build of `196a9418`, digres only.
- **Machine:** a GCP VM, 4 Neoverse-V2 processors.
- **Table:** 10 million rows, as in `bench/rowstore/`, with
  indexes on `k1`, `k2` and `k3`. Both copies come from one
  load, and the index on `k1` is built anew in each.
- **Method:** prepared, 4 threads, 4 GB of `shared_buffers`,
  10 s of warm-up, 30 s measured, 3 rounds, the two copies in
  turn. A write run starts from a copy of the base.
- **mix:** 40% `read-pk`, 40% `read-range`, 10% `update` of
  `n`, 5% `insert`, 5% `update-key`.

## Medians

| workload | clients | tps plain | tps cover | ratio | p99 ms plain | p99 ms cover | KB/txn plain | KB/txn cover |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| read-range | 1 | 3,496 | 11,796 | 3.37 | 0.33 | 0.11 | 0.01 | 0.00 |\n| read-range | 16 | 13,261 | 42,004 | 3.17 | 2.78 | 0.76 | 0.00 | 0.00 |\n| read-range | 64 | 13,664 | 45,893 | 3.36 | 12.28 | 4.31 | 0.01 | 0.00 |\n| read-pk | 1 | 35,802 | 35,311 | 0.99 | 0.04 | 0.04 | 0.00 | 0.00 |\n| read-pk | 16 | 125,302 | 125,542 | 1.00 | 0.25 | 0.25 | 0.00 | 0.00 |\n| read-pk | 64 | 142,019 | 141,372 | 1.00 | 1.05 | 1.06 | 0.00 | 0.00 |\n| mix | 1 | 3,411 | 4,979 | 1.46 | 1.53 | 1.62 | 1.15 | 1.30 |\n| mix | 16 | 15,597 | 27,277 | 1.75 | 5.45 | 3.62 | 0.64 | 0.58 |\n| mix | 64 | 18,293 | 36,099 | 1.97 | 20.25 | 11.14 | 0.38 | 0.32 |\n| update | 1 | 1,798 | 1,444 | 0.80 | 1.72 | 1.96 | 5.41 | 6.64 |\n| update | 16 | 14,145 | 10,403 | 0.74 | 2.37 | 3.57 | 1.60 | 2.16 |\n| update | 64 | 27,417 | 18,900 | 0.69 | 4.28 | 5.71 | 1.53 | 1.81 |\n| update-key | 1 | 1,505 | 1,435 | 0.95 | 1.91 | 1.96 | 6.21 | 6.65 |\n| update-key | 16 | 11,118 | 10,239 | 0.92 | 3.17 | 3.72 | 1.98 | 2.20 |\n| update-key | 64 | 19,068 | 17,742 | 0.93 | 7.25 | 7.62 | 1.70 | 1.95 |\n| insert | 1 | 1,779 | 1,767 | 0.99 | 1.76 | 1.80 | 5.53 | 5.63 |\n| insert | 16 | 14,096 | 14,086 | 1.00 | 2.38 | 2.28 | 1.52 | 2.17 |\n| insert | 64 | 26,753 | 25,612 | 0.96 | 4.07 | 4.20 | 1.23 | 1.59 |\n
## Size and plans

| | plain | cover |
|---|--:|--:|
| index on `k1` | 312 MB | 1,282 MB |
| database, settled | 2,247 MB | 3,217 MB |
| time to build the index | 162 s | 224 s |
| rows fetched by `read-range` | 100 | 0 |

```
== plain
Aggregate (actual rows=1.00 loops=1)
  ->  Index Scan using t_k1 on t (actual rows=100.00 loops=1)
        Index Cond: ((k1 >= 4242) AND (k1 <= 4341))
        Index Searches: 1
100|0|10000
312 MB
2240	bench/build/cover/plain
== cover
Aggregate (actual rows=1.00 loops=1)
  ->  Index Only Scan using t_k1 on t (actual rows=100.00 loops=1)
        Index Cond: ((k1 >= 4242) AND (k1 <= 4341))
        Heap Fetches: 0
        Index Searches: 1
100|0|10000
1282 MB
3210	bench/build/cover/cover
```

## Not measured

- Data larger than the cache, and old snapshots.
- The size after the write runs: their copies were removed.
- PostgreSQL.

## All runs

```
plain	read-range	1	1	3197	0.288	0.997	0.01	-
cover	read-range	1	1	11693	0.084	0.107	0.01	-
plain	read-range	16	1	13393	1.169	2.687	0.00	-
cover	read-range	16	1	42502	0.364	0.707	0.00	-
plain	read-range	64	1	13499	4.399	12.883	0.01	-
cover	read-range	64	1	45893	1.093	4.327	0.00	-
cover	read-range	1	2	12154	0.080	0.104	0.00	-
plain	read-range	1	2	3496	0.285	0.325	0.03	-
cover	read-range	16	2	41369	0.366	0.801	0.00	-
plain	read-range	16	2	13261	1.177	2.781	0.00	-
cover	read-range	64	2	45986	1.086	4.203	0.00	-
plain	read-range	64	2	13664	4.358	12.276	0.01	-
plain	read-range	1	3	3573	0.278	0.318	0.01	-
cover	read-range	1	3	11796	0.082	0.107	0.00	-
plain	read-range	16	3	13202	1.180	2.793	0.01	-
cover	read-range	16	3	42004	0.362	0.763	0.00	-
plain	read-range	64	3	13695	4.307	12.252	0.00	-
cover	read-range	64	3	45743	1.088	4.310	0.00	-
plain	read-pk	1	1	35409	0.027	0.040	0.00	-
cover	read-pk	1	1	36160	0.026	0.041	0.00	-
plain	read-pk	16	1	125302	0.102	0.249	0.00	-
cover	read-pk	16	1	123830	0.103	0.248	0.00	-
plain	read-pk	64	1	142019	0.376	1.055	0.00	-
cover	read-pk	64	1	141167	0.379	1.057	0.00	-
cover	read-pk	1	2	35264	0.027	0.041	0.00	-
plain	read-pk	1	2	35802	0.027	0.040	0.00	-
cover	read-pk	16	2	126378	0.099	0.247	0.00	-
plain	read-pk	16	2	121622	0.102	0.257	0.00	-
cover	read-pk	64	2	144805	0.369	1.041	0.00	-
plain	read-pk	64	2	139179	0.382	1.111	0.00	-
plain	read-pk	1	3	37377	0.026	0.039	0.00	-
cover	read-pk	1	3	35311	0.027	0.040	0.00	-
plain	read-pk	16	3	127402	0.102	0.244	0.00	-
cover	read-pk	16	3	125542	0.106	0.248	0.00	-
plain	read-pk	64	3	145810	0.371	0.976	0.00	-
cover	read-pk	64	3	141372	0.377	1.079	0.00	-
plain	mix	1	1	3400	0.359	1.530	1.15	read-pk:0.04/0.06;read-range:0.37/0.44;update:0.50/1.87;insert:0.51/2.02;update-key:0.54/2.13
cover	mix	1	1	4979	0.099	1.617	1.30	read-pk:0.05/0.07;read-range:0.11/0.17;update:0.54/2.03;insert:0.49/1.83;update-key:0.54/2.02
plain	mix	16	1	15696	0.470	5.410	0.63	read-pk:0.07/1.76;read-range:0.48/2.33;update:2.99/6.74;insert:3.01/6.67;update-key:3.13/6.84
cover	mix	16	1	27277	0.157	3.617	0.58	read-pk:0.07/0.79;read-range:0.16/0.90;update:2.10/4.41;insert:1.96/4.26;update-key:2.10/4.38
plain	mix	64	1	18338	1.230	20.127	0.37	read-pk:0.63/6.94;read-range:1.08/7.73;update:11.17/25.52;insert:11.15/25.13;update-key:11.63/26.57
cover	mix	64	1	36548	0.360	10.976	0.32	read-pk:0.21/3.06;read-range:0.30/3.28;update:6.68/13.87;insert:5.90/12.51;update-key:6.64/14.00
cover	mix	1	2	4985	0.101	1.601	1.30	read-pk:0.05/0.07;read-range:0.11/0.17;update:0.55/1.95;insert:0.50/1.80;update-key:0.55/1.95
plain	mix	1	2	3418	0.360	1.524	1.15	read-pk:0.04/0.06;read-range:0.38/0.44;update:0.49/1.86;insert:0.51/1.83;update-key:0.54/1.94
cover	mix	16	2	27414	0.157	3.594	0.58	read-pk:0.07/0.79;read-range:0.16/0.91;update:2.10/4.39;insert:1.95/4.15;update-key:2.10/4.38
plain	mix	16	2	15594	0.469	5.477	0.64	read-pk:0.06/1.78;read-range:0.48/2.33;update:3.03/6.71;insert:3.06/6.85;update-key:3.18/6.88
cover	mix	64	2	36099	0.364	11.164	0.32	read-pk:0.22/3.09;read-range:0.30/3.31;update:6.75/14.05;insert:6.04/13.10;update-key:6.72/14.06
plain	mix	64	2	18112	1.247	20.387	0.38	read-pk:0.64/7.02;read-range:1.09/8.02;update:11.23/25.92;insert:11.25/25.12;update-key:11.66/27.06
plain	mix	1	3	3411	0.363	1.563	1.18	read-pk:0.04/0.06;read-range:0.38/0.44;update:0.50/1.83;insert:0.52/1.90;update-key:0.55/1.98
cover	mix	1	3	4977	0.099	1.619	1.31	read-pk:0.05/0.07;read-range:0.11/0.17;update:0.55/1.98;insert:0.49/1.78;update-key:0.55/2.02
plain	mix	16	3	15597	0.478	5.451	0.64	read-pk:0.07/1.77;read-range:0.49/2.35;update:3.01/6.79;insert:3.01/6.73;update-key:3.17/7.23
cover	mix	16	3	26908	0.157	3.721	0.59	read-pk:0.07/0.77;read-range:0.16/0.91;update:2.13/4.54;insert:1.99/4.38;update-key:2.14/4.53
plain	mix	64	3	18293	1.230	20.246	0.38	read-pk:0.63/6.91;read-range:1.08/7.81;update:11.22/25.26;insert:11.22/26.08;update-key:11.54/26.45
cover	mix	64	3	36023	0.364	11.142	0.32	read-pk:0.22/3.13;read-range:0.30/3.34;update:6.78/14.06;insert:6.02/12.83;update-key:6.79/13.96
plain	update	1	1	1798	0.460	1.724	5.40	-
cover	update	1	1	1444	0.540	1.949	6.64	-
plain	update	16	1	14145	1.002	2.369	1.60	-
cover	update	16	1	10333	1.387	3.566	2.16	-
plain	update	64	1	27527	2.093	4.006	1.53	-
cover	update	64	1	18862	3.138	5.710	1.82	-
cover	update	1	2	1442	0.544	1.970	6.65	-
plain	update	1	2	1810	0.461	1.743	5.42	-
cover	update	16	2	10403	1.382	3.567	2.17	-
plain	update	16	2	14150	1.000	2.388	1.59	-
cover	update	64	2	19034	3.108	5.794	1.81	-
plain	update	64	2	27417	2.092	4.279	1.53	-
plain	update	1	3	1797	0.463	1.718	5.41	-
cover	update	1	3	1457	0.536	1.955	6.63	-
plain	update	16	3	14111	1.008	2.343	1.60	-
cover	update	16	3	10437	1.368	3.628	2.15	-
plain	update	64	3	27206	2.102	4.419	1.54	-
cover	update	64	3	18900	3.114	5.694	1.81	-
plain	update-key	1	1	1505	0.534	1.914	6.27	-
cover	update-key	1	1	1448	0.543	1.924	6.65	-
plain	update-key	16	1	11244	1.269	3.109	1.96	-
cover	update-key	16	1	10505	1.369	3.543	2.16	-
plain	update-key	64	1	19163	3.035	7.246	1.70	-
cover	update-key	64	1	17475	3.287	7.819	1.97	-
cover	update-key	1	2	1435	0.545	1.956	6.65	-
plain	update-key	1	2	1498	0.537	1.905	6.21	-
cover	update-key	16	2	10239	1.390	3.717	2.20	-
plain	update-key	16	2	11118	1.284	3.169	1.98	-
cover	update-key	64	2	17742	3.259	7.620	1.95	-
plain	update-key	64	2	18976	3.059	7.366	1.67	-
plain	update-key	1	3	1528	0.520	1.900	6.21	-
cover	update-key	1	3	1425	0.545	1.965	6.70	-
plain	update-key	16	3	11081	1.280	3.199	1.98	-
cover	update-key	16	3	10142	1.390	3.777	2.21	-
plain	update-key	64	3	19068	3.034	7.243	1.70	-
cover	update-key	64	3	17787	3.260	7.412	1.95	-
plain	insert	1	1	1779	0.463	1.765	5.53	-
cover	insert	1	1	1767	0.460	1.803	5.62	-
plain	insert	16	1	14096	1.016	2.379	1.52	-
cover	insert	16	1	14337	1.003	2.215	2.14	-
plain	insert	64	1	26532	2.239	4.093	1.23	-
cover	insert	64	1	25612	2.283	4.199	1.58	-
cover	insert	1	2	1773	0.465	1.744	5.63	-
plain	insert	1	2	1796	0.455	1.768	5.53	-
cover	insert	16	2	13988	1.011	2.339	2.19	-
plain	insert	16	2	13974	1.020	2.385	1.53	-
cover	insert	64	2	25667	2.275	4.210	1.59	-
plain	insert	64	2	26753	2.224	4.066	1.23	-
plain	insert	1	3	1779	0.464	1.737	5.52	-
cover	insert	1	3	1754	0.463	1.796	5.64	-
plain	insert	16	3	14124	1.009	2.371	1.52	-
cover	insert	16	3	14086	1.014	2.281	2.17	-
plain	insert	64	3	26764	2.218	4.050	1.23	-
cover	insert	64	3	25532	2.274	4.143	1.59	-
```
