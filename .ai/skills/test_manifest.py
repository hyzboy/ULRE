import json
import unittest
from pathlib import Path


SKILLS_DIR = Path(__file__).resolve().parent


class SkillManifestTest(unittest.TestCase):
    def test_manifest_covers_skills_and_references(self):
        manifest = json.loads((SKILLS_DIR / "manifest.json").read_text(encoding="utf-8"))
        skills = manifest["skills"]
        ids = [skill["id"] for skill in skills]
        paths = [skill["path"] for skill in skills]

        self.assertEqual(len(ids), len(set(ids)), "skill IDs must be unique")
        self.assertEqual(len(paths), len(set(paths)), "skill paths must be unique")
        self.assertEqual(set(paths), {path.name for path in SKILLS_DIR.glob("SKILL_*.md")})

        for learning_path in manifest["learning_paths"]:
            self.assertFalse(set(learning_path["skills"]) - set(ids), learning_path["name"])
        for name, command in manifest["ai_commands"].items():
            self.assertIn(command["skill"], ids, name)
            self.assertFalse(set(command["requires"]) - set(ids), name)


if __name__ == "__main__":
    unittest.main()
