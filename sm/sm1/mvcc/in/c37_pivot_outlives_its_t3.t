# c37 -- c07, with T1 gone from the tracker before T3 reads.
#
# T2 --rw--> T1, and T1 commits first. T3 begins after that, so
# it sees T1's write. T2 commits, and then T4, which touches
# none of their rows, ends: no snapshot is older than T1's
# commit now, so T1's tracking is dropped at T4's end. T2's
# stays, as T3 overlaps it. T3 then reads past T2's write:
# T3 --rw--> T2, a committed pivot. T3 saw T1, T1 did not see
# T2, and T3 did not either, so at S+S not all three may commit,
# as in c07 (ISSUE 1.32).

pairings all
session T1
session T2
session T3
session T4
seed R1 0
seed R2 0
seed R3 0

@1 T2 begin
@2 T2 read R1
@3 T1 begin
@4 T1 write R1 20
@5 T1 commit
@6 T3 begin
@7 T3 read R3
@8 T2 write R2 -12
@9 T2 commit
@10 T4 begin
@11 T4 read R3
@12 T4 commit
@13 T3 read R1
@13 T3 read R2
@14 T3 commit?
@15 check committed T1 T2 T4
@15 check committed T1 T2 T3 when rr
@15 check committed T1 T2 T3 when rr+s
@15 check not-all-committed T1 T2 T3 when s+s
