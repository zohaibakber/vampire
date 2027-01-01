# Where this came from

`skills/blood` from [anomalyco/blood](https://github.com/anomalyco/blood) at tag `v0.0.30`, unchanged, under the MIT license in [LICENSE](LICENSE).

When `toolchain` in `package.blood` moves, take the same folder from the new tag, read what changed and put the new tag above:

```sh
tag=v0.0.30
git clone --depth 1 --branch "$tag" https://github.com/anomalyco/blood.git "${TMPDIR:-/tmp}/blood-$tag"
git rm -rq .claude/skills/blood/SKILL.md .claude/skills/blood/references .claude/skills/blood/examples
cp -r "${TMPDIR:-/tmp}/blood-$tag/skills/blood" .claude/skills/
git add .claude/skills/blood && git diff --cached .claude/skills/blood
```
