---
id: missing-callbacks
name: Missing Callbacks
paths:
  - "src/**"
  - "gamedata/**"
---
None of the third party mods must overwrite this repo scripts, configs or other gamedata files. CI action packs script into db archive and supplies with each release, it means that a mismatch between exe version and archive version would be a deliberate action. Do not raise issues such as "A mod that overrides `<repo_script>.script` with that version, or an install that updates the engine without the new script"