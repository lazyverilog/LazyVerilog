# Items checked and found done

| item | done by | checked with |
|---|---|---|
| main CI macOS red after #287-#302 (cancelled jobs) | runner capacity, not code | CI run 51674970076 on b957237: every job green, darwin-x64 and darwin-arm64 included; the cancelled jobs of 96ed77f/7084dec had "not acquired by Runner" |
| abort at teardown (`terminate called without an active exception`) | #310 | the argument-hints test: 116 of 300 aborts before, 0 of 300 after; ThreadSanitizer clean on it |
