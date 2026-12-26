# Items checked and found done

| item | done by | checked with |
|---|---|---|
| main CI macOS red after #287-#302 (cancelled jobs) | runner capacity, not code | CI run 51674970076 on b957237: every job green, darwin-x64 and darwin-arm64 included; the cancelled jobs of 96ed77f/7084dec had "not acquired by Runner" |
| abort at teardown (`terminate called without an active exception`) | #310 | the argument-hints test: 116 of 300 aborts before, 0 of 300 after; ThreadSanitizer clean on it |
| a UVM/statement macro as an argument or a list item takes a line of its own | #317 | 1376 corpus files unchanged; 18,000 generated blocks and 5000 macro arguments; review 7-9 |
| a `with { }` or `cross { }` of macros is laid out as a concatenation | #317 | same |
| a chained `? :` with a macro before a `:` stays on one line past the limit | #318 | 49 operand kinds in 5 places; corpus unchanged; review 7, 9 |
