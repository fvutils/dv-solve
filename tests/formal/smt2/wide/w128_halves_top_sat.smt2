(set-logic QF_BV)
; both 64-bit halves of a wide var equal, top bit set
(declare-const x (_ BitVec 128))
(assert (= ((_ extract 63 0) x) ((_ extract 127 64) x)))
(assert (= ((_ extract 127 127) x) #b1))
(check-sat)
