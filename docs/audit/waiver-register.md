# Waiver register: how to request a waiver

Copyright(C) 2026 VP-V contributors. SPDX-License-Identifier: GPL-3.0-only.

**The rule (TEAM-RULES "Waivers", owner 11-29).** A WAIVER trailer alone waives NOTHING. Every new waiver needs two things:

1. An entry in `docs/audit/waiver-register.json`: grantor coordinator or owner, date, reason, finding, status "granted".
2. A grant file `<gate root>/waiver-grants/<ID>.md` containing "GRANT <ID>" and a `Commits:` line that lists every commit it covers. The gate root is the coordinator's handover folder (VP_GATE_ROOT, or the checker's DEFAULT_GATE_ROOT); it must lie outside the repository. Only the coordinator or the owner writes the grant file.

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
3. **The coordinator (or the owner) reviews the commit and writes the grant file** `waiver-grants/<ID>.md`:
   ```
   GRANT <ID>                 (or GRANT-WITH-CONDITIONS <ID>; the whole line, nothing else on it)
   Grantor: coordinator (...), YYYY-MM-DD     (or: Grantor: owner ...; the FIRST Grantor: line counts)
   Commits: <sha>[, <sha>...]
   Basis: <what was reviewed and why it is granted>
   ```
   - **Commits line format:** `Commits: <sha>[, <sha>...]`. Each sha is a full sha, or a prefix of at least 9 hex characters that names exactly one commit in the repository. Separate shas with commas or spaces. Use more than one `Commits:` line if you like; they add up.
   - The grant waives **only** the commits it lists. Copying the trailer onto another commit waives nothing.
   - A `Waives: <sha>` follow-up counts only when the waived sha is also listed.
   - After a rebase or cherry-pick, add the new shas to the Commits line.
   - A grant with no Commits line waives nothing.
   - **To revoke, rename the file to `<ID>.REVOKED.md`.** A revocation line in the file is the second safeguard:
     - a line such as `REVOKED <ID> <date> <why>`, in any case;
     - the verdict word may follow markdown markers (`-` `*` `#` `>` `+` `|` `[` `(` `_` `~`, `1.`), Unicode spaces, and up to two labels such as `Status:`, `Note:`, `Update 11-30:`, `2026-11-30:` or `Status =`; it may also start a table cell;
     - revocation words: `REVOKED`, `SUPERSEDED`, `RESCINDED`, `CANCELLED`, `VOID`, `RETRACTED`; refusal words: `REJECTED`, `NOT GRANTED`, `DENIED`, `REFUSED`, `DECLINED`, `WITHDRAWN`;
     - such a line revokes the grant of the file it is in, **whatever ids it names**: `REVOKED: superseded by WAIVER-X` revokes this grant;
     - a mention mid-sentence does not count, so write the verdict word first.
4. **Only then does the register entry go in.** The entry is added in the package (or at merge, by the lead):
   ```json
   {"id": "WAIVER-<ID>", "grantor": "coordinator", "date": "YYYY-MM-DD", "reason": "...", "finding": "...",
    "grant_record": "waiver-grants/WAIVER-<ID>.md", "status": "granted"}
   ```
   To add entries for every grant file that exists, run `python -I tools/gen_waiver_register_legacy.py`. It regenerates the file, then `--check` confirms it is current. The register edit is itself a guarded change, so the commit carries a granted trailer: per merge, a register commit under `WAIVER-REGISTER-<pkg>`.

## What the checker accepts

The register is read **from the range tip commit**, never from the working tree. These are rc 2:
- a malformed register: a duplicate id or JSON key, a missing field, an unknown grantor or status, or a moved legacy range;
- a legacy sha outside fc757b1bc..57f9a545a;
- a gate root inside the repository.

| Commit | Waived when |
|---|---|
| An ancestor of fc757b1bc (before W2) | Old rule: the trailer or the ledger. |
| In fc757b1bc..57f9a545a (W2-W6) | Every trailer id is a legacy entry that lists this commit's sha. These entries are generated from git log, with the statuses from waiver-triage.md and the full waiver check. |
| Any other commit, including lanes on other branches such as TD | Every trailer id is a "granted" entry, and its grant file meets all of these conditions: <ul><li>It is in the gate root and non-empty.</li><li>It has a whole `GRANT <ID>` line.</li><li>Its first `Grantor:` line is the entry's grantor.</li><li>Its `Commits:` line lists this commit.</li><li>It has no revocation or refusal line, and it is not a `.REVOKED` file.</li></ul> |

A trailer that fails these conditions leaves the commit flagged as **unregistered**:
- a trailer without an entry;
- an entry without its grant file;
- a grant for another id;
- a grant that does not list the commit;
- a legacy id reused on a later commit.

A `Waives: <sha>` follow-up counts only when the waiving commit's own trailers pass, and the waived sha is on that grant's Commits line. A `Waives:` line in a W2-W6 or pre-register commit may waive only a commit of W2-W6 or older (an ancestor of 57f9a545a), never a later one.

The ledger (`docs/audit/waiver-ledger.json`, with sha-bound gate records) still waives W2-W6 and older commits. For any later commit, its `waiver_id` must also resolve through the register for that commit, the same rule as a trailer (TEAM-RULES:83).

**Merge commits.** We land packages with `git merge --no-ff`, so a merge can carry its own change in a conflict resolution or an "evil merge" edit.
- Every merge after 57f9a545a is judged by `git show --remerge-diff`: only what the merge changed against git's automatic re-merge counts.
- Not counted: conflict markers, the diff3 base section, and the discarded side of the second parent (the merged branch). A clean merge, a union resolution, or a conflict resolved to the first parent's text has no change.
- Counted: first-parent (integration-line) lines lost in the resolution, so a conflict resolved to the merged branch's text that drops an integration-line test line is flagged; lines removed outside a conflict; every added line.
- A flagged merge needs a granted waiver whose Commits line lists the merge sha. An octopus merge is judged by its whole diff against the first parent.

**Register and grant folder must agree.** When the range tip carries the register, the checker compares it with `<gate root>/waiver-grants`:
- a grant file (not `.REVOKED`) with no "granted" entry is a `FAIL register` line;
- a "granted" entry whose grant file is missing or not a valid grant is a `FAIL register` line.

Both make `--strict` exit 1. The fix is a register commit under `WAIVER-REGISTER-<pkg>`, normally made by the lead at merge. So a grant file waives on a branch only once that branch's register has the entry; a branch without the register waives nothing after fc757b1bc.

**Conditional grants.** The checker treats GRANT-WITH-CONDITIONS like GRANT. The fix lead tracks each grant's conditions on the merge checklist at every merge; an open condition blocks that merge.

The first summary line splits waivers: register, legacy, late, trailer (pre-register) and ledger. The second prints register-waived, legacy, late, pre-register trailer and unregistered.

## Legacy statuses

- "legacy - triaged (<full-check class>; heuristic <triage class>)".
- "suspicious - fix in <package>" for every SUSPICIOUS commit of waiver-triage.md and waiver-full-part-00..03.md.
- A few special rows; see the generator's SPECIAL table.

When the follow-up triage verdicts change a status, regenerate the file and commit it under a granted waiver.
