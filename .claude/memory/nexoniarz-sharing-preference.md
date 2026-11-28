---
name: nexoniarz-sharing-preference
description: Does not want unfinished work shared or published anywhere
metadata: 
  node_type: memory
  type: user
  originSessionId: d1a1ea76-f919-411c-b0ef-0e1bc5064563
  modified: 2026-08-01T17:16:58.232Z
---

Strongly does not want to share work that isn't finished. Stated while
explaining an aversion to git ("you need to login to github or gitlab to use
it and this is stupid... I don't like to share stuff that aren't done").

**Why:** it's about publishing, not about version control — the objection was
based on believing git requires a hosted account.

**How to apply:** never push, publish, or otherwise send this work anywhere
without being asked. Local-only git is fine and was accepted once clarified
that `git init` needs no account and uploads nothing — but do not assume that
extends to any remote. Ask before anything leaves the machine.

**Update 2026-11-16:** the owner asked for a commit *and a push to pandor.pl* ("Commit or and push it to
pandor.pl"). Pushing to pandor when asked is wanted; still never push unasked. Pandor is a Gitea server:
`git push pandor main` needs the owner's login, which git asks for through KDE's ksshaskpass dialog -- Claude
cannot and must not supply it, so the push hangs from Claude's shell. Commit locally and ask the owner to run
`! git push pandor main` themselves.

**Update 2026-11-24:** the owner asked to post the repo on GitHub with gh: https://github.com/Nexoniarz/SchOS,
public (owner's choice), remote name `github`; `main` tracks github/main. Left out of commits: NXProject (its own
git repo) and .agents/ (agent board). Pandor is Forgejo now and still needs the owner's login: they run
`! git push pandor main --tags`.
