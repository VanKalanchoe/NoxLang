# Sphinx configuration for Read the Docs / GitHub Pages hosting
project = "NoxLang"
copyright = "2026, NoxLang Contributors"
author = "NoxLang Contributors"
release = "0.2.0"
version = "0.2.0"

extensions = [
    "myst_parser",
    "sphinx_rtd_theme",
    "sphinx_copybutton",
]

myst_enable_extensions = ["colon_fence", "deflist", "tasklist"]
source_suffix = {".md": "markdown"}
master_doc = "index"
exclude_patterns = ["_build", "index.html", "assets"]

html_theme = "sphinx_rtd_theme"
html_title = "NoxLang Documentation"
html_static_path = ["assets"]
