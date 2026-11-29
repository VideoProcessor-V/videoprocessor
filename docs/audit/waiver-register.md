# Waiver register: how to request a waiver

Copyright(C) 2026 VP-V contributors. SPDX-License-Identifier: GPL-3.0-only.

**The rule (TEAM-RULES "Waivers", owner 11-29).** A WAIVER trailer alone waives NOTHING. Every new waiver needs two things:

1. An entry in `docs/audit/waiver-register.json`: grantor coordinator or owner, date, reason, finding, status "granted".
2. A grant file `<gate root>/waiver-grants/<ID>.md` (the coordinator's handover folder; VP_GATE_ROOT, or the checker's DEFAULT_GATE_ROOT) containing "GRANT <ID>". Only the coordinator or the owner writes it.

Coders request a waiver; they never grant one.

## When you need one

`tools/check_test_tamper.py` flags any commit that touches a guarded file class without a waiver. The guarded classes are tests (anything other than add-only), checkers, baselines and budgets, the hook approvals, the waiver ledger and this register, ProductRows owner folders, allow-lists and Bill-owned files. The checker's docstring lists them. Revert the change if you can. Otherwise:

1. **The coder asks the lead.** Commit the change locally with a trailer line `WAIVER-<ID>: <why>` at the start of a line. Send your lead:
   - the id and the commit sha;
   - the finding or owner decision it serves;
   - the diff summary;
   - for a test change, the DERIVED bar: where the threshold or expected value comes from (a decision, a measurement or a derivation, never "it passes now");
   - the MUTATION proof: a deliberate break of the code under test turns the test red, with the TRX or output path.
2. **The lead asks the coordinator,** with the same facts.
3. **The coordinator (or the owner) reviews the commit and writes the grant file** `waiver-grants/<ID>.md`. Its first lines are:
   ```
   GRANT <ID>                 (or GRANT-WITH-CONDITIONS <ID>)
   Grantor: coordinator (...), YYYY-MM-DD     (or: Grantor: owner ...)
   Basis: <what was reviewed and why it is granted>
   ```
4. **Only then does the register entry go in.** The entry is added in the package (or at merge, by the lead):
   ```json
   {"id": "WAIVER-<ID>", "grantor": "coordinator", "date": "YYYY-MM-DD", "reason": "...", "finding": "...",
    "grant_record": "waiver-grants/WAIVER-<ID>.md", "status": "granted"}
   ```
   To add entries for every grant file that exists, run `python -I tools/gen_waiver_register_legacy.py`. It regenerates the file, then `--check` confirms it is current. The register edit is itself a guarded change, so the commit carries a granted trailer.

## What the checker accepts

The register is read **from the range tip commit**, never from the working tree. A malformed register is rc 2: a duplicate id, a missing field, an unknown grantor or status, or a moved legacy range.

| Commit | Waived when |
|---|---|
| An ancestor of fc757b1bc (before W2) | Old rule: the trailer or the ledger. |
| In fc757b1bc..57f9a545a (W2-W6) | Every trailer id is a legacy entry that lists this commit's sha. These entries are generated from git log, with the statuses from waiver-triage.md and the full waiver check. |
| Any other commit, including lanes on other branches such as TD | Every trailer id is a "granted" entry, and its grant file meets all of these conditions: <ul><li>It is inside the gate root and non-empty.</li><li>It has a `GRANT <ID>` line with no negative word.</li><li>It has a `Grantor: <grantor>` line.</li><li>It has no REVOKED line, and it is not a `.REVOKED` file.</li></ul> |

A trailer that fails these conditions leaves the commit flagged as **unregistered**:
- a trailer without an entry;
- an entry without its grant file;
- a grant for another id;
- a legacy id reused on a later commit.

A `Waives: <sha>` follow-up counts only when the waiving commit's own trailers pass. The ledger (`docs/audit/waiver-ledger.json`, with sha-bound gate records) keeps working as before.

Grant files are valid at once for every branch. A TD lane can get its grant files now and add the entries when it carries this register.

The summary line prints: register-waived, legacy, late, pre-register trailer and unregistered.

## Legacy statuses

- "legacy - triaged (<full-check class>; heuristic <triage class>)".
- "suspicious - fix in <package>" for every SUSPICIOUS commit of waiver-triage.md and waiver-full-part-00..03.md.
- A few special rows; see the generator's SPECIAL table.

When the follow-up triage verdicts change a status, regenerate the file and commit it under a granted waiver.
