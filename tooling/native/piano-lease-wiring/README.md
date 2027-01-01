# piano-lease-wiring: rate changes under a moving desktop

The tablet row of W-570 (GitHub #43: panic `IOGMD: not wired for the IODMACommand`, v1.3.7). Root, a user logged in, about 45 s. Save your
work first: a kernel without the fix can panic.

```sh
bash lease-wiring.sh
```

It opens and closes Mission Control and moves the panel between 60 Hz and the chosen rate, with Low Power Mode's notification. Nothing is
saved. At the end it reads three numbers:

- **Swaps given back**: pictures the display driver returned without showing them. Before the fix each of them took one wiring of its
  surfaces away from another holder. 0 makes the run weak: the fault had no chance.
- **Surfaces lent to the display**, and how many were **read page by page because their wiring was new**. Only such a read could meet the
  panic. New windows and new surfaces count here too, so there is no limit to hold the number against; compare two kernels.

| Verdict | Meaning |
|---|---|
| `PASS` | No panic although swaps were given back. |
| `WEAK` | No panic, but no swap was given back. Run it again with 144 Hz chosen. |
| `VOID` | The rate did not change, or no surface went to the display directly. Nothing was tested. |
