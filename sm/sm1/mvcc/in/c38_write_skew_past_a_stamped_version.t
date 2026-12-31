# c38 -- a write skew whose version a third write moved.
#
# T1 --rw--> T2 and T2 --rw--> T1, on R1 and R2. T3 writes R1
# after T2 committed, so T2's version moves out of the row's
# place, stamped with its commit_ts and without its xid. T1 then
# reads past both, and still owes T2 the edge: at S+S not both
# T1 and T2 may commit (ISSUE 1.88).

pairings all
session T1
session T2
session T3
seed R1 0
seed R2 0
seed R3 0

@1 T1 begin
@2 T1 read R3
@3 T2 begin
@4 T2 read R2
@5 T2 write R1 10
@6 T2 commit
@7 T3 begin
@8 T3 write R1 11
@9 T3 commit
@10 T1 read R1
@11 T1 write R2 100
@12 T1 commit?
@13 check committed T2 T3
@13 check committed T1 T2 T3 when rr
@13 check committed T1 T2 T3 when rr+s
@13 check not-all-committed T1 T2 when s+s
