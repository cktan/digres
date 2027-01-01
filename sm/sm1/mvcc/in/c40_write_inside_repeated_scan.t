# c40 -- a write inside a part that one of three scans read.
#
# T1 scans the range three times from the same key: one row, two
# rows, and one row again. The three are tracked as one range. It
# must reach R2, which only the second scan read: the first must
# not hide the second, nor the third cut it. T1 --rw--> T2 stands
# by T2's write of R2, and T2 --rw--> T1 by T1's write of R6.

pairings all
session T1
session T2
seed R1 0
seed R2 0
seed R6 0

@1 T1 begin
@1 T2 begin
@2 T1 open C R1 R5
@3 T1 next C
@4 T1 close C
@5 T1 open C R1 R5
@6 T1 next C
@7 T1 next C
@8 T1 close C
@9 T1 open C R1 R5
@10 T1 next C
@11 T1 close C
@12 T2 write R2 t2
@13 T2 read R6
@14 T1 write R6 t1
@15 T1 commit?
@16 T2 commit?
@17 check committed T1 T2 when rr
@17 check committed T1 T2 when rr+s
@17 check at-most-one-committed T1 T2 when s+s
