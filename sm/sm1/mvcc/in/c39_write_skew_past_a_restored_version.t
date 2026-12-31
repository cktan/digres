# c39 -- c38, with T3 rolled back.
#
# The rollback puts T2's stamped version back in the row's
# place. T1 reads past it, and owes T2 the edge as in c38.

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
@9 T3 abort
@10 T1 read R1
@11 T1 write R2 100
@12 T1 commit?
@13 check committed T2
@13 check committed T1 T2 when rr
@13 check committed T1 T2 when rr+s
@13 check not-all-committed T1 T2 when s+s
