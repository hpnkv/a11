"""Check portable UTF-8 skill files and asset references."""

from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import url2pathname

from a11.sdk.skill import Skill


def test_skill_loaders_preserve_utf8_and_assets_have_portable_names(tmp_path):
    root = tmp_path / "skill λ 文件"
    assets = root / "assets"
    assets.mkdir(parents=True)
    body = "# Café → λ 文件 😀\n"
    document = (
        "---\nname: utf8-skill\ndescription: Portable skill\n---\n" + body
    )
    path = root / "SKILL.md"
    path.write_text(document, encoding="utf-8")
    asset = assets / "diagram # 文件.txt"
    asset.write_bytes(b"asset")

    assert Skill.from_file(str(path)).body.strip() == body.strip()
    skill = Skill.from_directory(root)
    assert skill.body.strip() == body.strip()
    assert len(skill.assets) == 1
    reference = skill.assets[0]
    assert reference.filename == "assets/diagram # 文件.txt"
    parsed = urlsplit(reference.url)
    assert parsed.scheme == "file"
    assert parsed.fragment == ""
    assert Path(url2pathname(parsed.path)) == asset.absolute()
