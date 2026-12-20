# s13 -- REPEATABLE READ: a statement older than the seal of a row
# hides the row from its transaction, in one write.
#
# S seals R1 after T1's statement took its snapshot, so T1 still
# reads R1. T1 deletes the row where the seal put it, and then puts
# a tombstone over the seal's (COLSTORE.md §9). The write is R1's
# one change in the statement: a second one is `selfmodified`. The
# statement still reads R1, as it sees none of its own changes, and
# the next statement does not. Over the live row R2 the write is
# `dupkey`, as an insert is.

pairings rr
session T1 rr
session S rc
seed R1 0
seed R2 0

@1 T1 begin
@2 T1 stmt
@3 T1 read R1
@3 check last T1 0
@4 S begin
@5 S seal R1
@6 S commit
@7 T1 delete R1
@7 check last T1 sealed
@8 T1 hide R1
@8 check last T1 ok
@9 T1 read R1
@9 check last T1 0
@10 T1 delete R1
@10 check last T1 selfmodified
@11 T1 hide R2
@11 check last T1 dupkey
@12 T1 stmt
@13 T1 read R1
@13 check last T1 -
@14 T1 scan R1 R2
@15 T1 commit
@16 check committed S T1
@16 check row R1 -
@16 check row R2 0
