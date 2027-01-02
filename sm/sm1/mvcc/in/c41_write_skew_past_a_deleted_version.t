# c41 -- c38, with T3 deleting the row.
#
# T3's delete moves T2's version out of the row's place, stamped
# with its commit_ts and without its xid, as an update does. T1
# then reads past the tombstone and T2's version, and still owes
# T2 the edge: at S+S not both T1 and T2 may commit (ISSUE 8.1).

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
@8 T3 delete R1
@9 T3 commit
@10 T1 read R1
@11 T1 write R2 100
@12 T1 commit?
@13 check committed T2 T3
@13 check committed T1 T2 T3 when rr
@13 check committed T1 T2 T3 when rr+s
@13 check not-all-committed T1 T2 when s+s
