(set-logic QF_BV)
(declare-const key (_ BitVec 256))
(check-sat)
(get-value (key))
