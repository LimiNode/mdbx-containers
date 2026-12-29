"""Check both Doxygen channels on Linux or directly inside an Actions ZIP."""
import argparse
from collections import Counter
from html.parser import HTMLParser
from pathlib import Path
import posixpath
import re
from urllib.parse import unquote, urlsplit
from zipfile import ZipFile


class Page(HTMLParser):
    def __init__(self, source):
        super().__init__()
        self.links = []
        self.anchors = set()
        self.title = ""
        self.in_title = False
        self.feed(source)
        self.close()

    def handle_starttag(self, tag, attrs):
        if tag == "title":
            self.in_title = True
        for key, value in attrs:
            if key in ("href", "src") and value:
                self.links.append(value)
            if value and (key == "id" or (tag == "a" and key == "name")):
                self.anchors.add(value)

    def handle_endtag(self, tag):
        if tag == "title":
            self.in_title = False

    def handle_data(self, data):
        if self.in_title:
            self.title += data


def check(files, read, published):
    errors = []
    missing, fragments, placeholders = Counter(), Counter(), Counter()
    pages = {}
    local = 0
    for name in sorted(files):
        if not name.endswith(".html"):
            continue
        source = read(name)
        pages[name] = page = Page(source)
        # Check the template, not dollar expressions in documented code.
        header = source.partition("<!-- end header part -->")[0]
        placeholders.update(re.findall(r"\$[a-zA-Z]\w*|VERSION_PLACEHOLDER", header))
        if "VERSION_PLACEHOLDER" in source and "VERSION_PLACEHOLDER" not in header:
            placeholders["VERSION_PLACEHOLDER"] += 1
        if not page.title or re.search(r"(?:^|[\s:])(?:[A-Za-z]:)?[/\\]\S", page.title):
            errors.append(f"{name}: missing title or absolute path: {page.title}")

    for name, page in pages.items():
        for link in page.links:
            url = urlsplit(link)
            if url.scheme or url.netloc:
                continue
            local += 1
            path = unquote(url.path)
            target = posixpath.normpath(posixpath.join(posixpath.dirname(name), path)) if path else name
            if path.endswith("/"):
                target = posixpath.join(target, "index.html")
            if target not in files:
                missing[target] += 1
            elif target in pages and url.fragment and unquote(url.fragment) not in pages[target].anchors:
                fragments[target + "#" + url.fragment] += 1

    print(f"HTML pages {len(pages)}, local href/src {local}")
    for kind, counts in [("missing paths", missing), ("missing fragments", fragments),
                         ("unexpanded placeholders", placeholders)]:
        print(f"{kind}: {len(counts)} distinct, {sum(counts.values())} occurrences")
        if counts:
            errors.append(f"{kind}: {counts.most_common(12)}")

    if published is not None:
        previous = {s for s in published.read().splitlines() if s.endswith(".html") and not s.startswith("dev/")}
        lost = previous.difference(pages)
        print(f"Published HTML paths preserved: {len(previous) - len(lost)}/{len(previous)}")
        if "index.html" not in previous or lost:
            errors.append(f"Invalid previous site or lost addresses: {sorted(lost)[:20]}")

    def require_link(name, link):
        if name not in pages or link not in pages[name].links:
            errors.append(f"Missing link: {name} -> {link}")

    require_link("index.html", "dev/index.html")
    require_link("dev/index.html", "../index.html")
    for guide, examples in [
        ("sync", ["sync_01_lifecycle_direct_peer", "sync_07_worker_observer", "sync_22_node_session_minimal"]),
        ("sync-logical", ["sync_23_key_value_logical_frame"]),
    ]:
        for example in examples:
            listing = example.replace("_", "__") + "_8cpp_source.html"
            for lang in ("", "-RU"):
                require_link(f"dev/md_docs_2{guide}{lang}.html", listing)
            if "dev/" + listing not in files or 'class="line"' not in read("dev/" + listing):
                errors.append(f"Missing source listing: {listing}")

    # The two file names intentionally differ only in case. A case-insensitive
    # extraction, or a stale navigation/search index, must not pass.
    def scripts(pattern):
        return "\n".join(read(name) for name in sorted(files) if re.fullmatch(pattern, name))

    directories = scripts(r"dev/dir_\w+\.js")
    navigation = scripts(r"dev/navtreeindex\d+\.js")
    search = [scripts(r"dev/search/" + kind + r"_\w+\.js") for kind in ("files", "all")]
    for folder, stem in [("common", "Config"), ("sync", "config")]:
        key = stem + "_8hpp"
        marker = "MDBX_CONTAINERS_HEADER_" + folder.upper() + "_CONFIG_HPP_INCLUDED"
        require_link(f"dev/{key}.html", f"{key}_source.html")
        require_link(f"dev/{key}_source.html", f"{key}.html")
        for suffix in [".html", "_source.html"]:
            path = key + suffix
            require_link("dev/files.html", path)
            page = pages.get("dev/" + path)
            if not page or f"/{folder}/{stem}.hpp " not in page.title or f'"{path}"' not in navigation:
                errors.append(f"Invalid title or navigation: {path}")
        script = "dev/" + key + ".js"
        if (any(f"../{key}.html'" not in index for index in search)
                or f'"{key}.html", "{key}"' not in directories
                or script not in files or marker not in read(script)):
            errors.append(f"Invalid search, directory or script: {key}")
    if errors:
        raise SystemExit("\n".join(errors[:30]))
    print("Both channels, example sources and Config/config search and navigation OK")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("site", type=Path)
    parser.add_argument("--published", type=argparse.FileType("r", encoding="utf-8"),
                        help="git ls-tree -r --name-only of gh-pages (use - for stdin)")
    args = parser.parse_args()
    if args.site.is_file():
        with ZipFile(args.site) as archive:
            names = archive.namelist()
            if len(set(names)) != len(names) or archive.testzip() is not None:
                raise SystemExit("Duplicate ZIP entries or CRC failure")
            check({s for s in names if not s.endswith("/")},
                  lambda name: archive.read(name).decode("utf-8"), args.published)
    else:
        files = {p.relative_to(args.site).as_posix() for p in args.site.rglob("*") if p.is_file()}
        check(files, lambda name: (args.site / name).read_text(encoding="utf-8"), args.published)


if __name__ == "__main__":
    main()
