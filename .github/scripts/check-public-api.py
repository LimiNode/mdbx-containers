"""Check a defined public C++ surface independently of the full Doxygen site."""
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[2]
INPUTS = (
    "AnyValueTable.hpp", "KeyTable.hpp", "KeyMultiValueTable.hpp",
    "KeyOrderedMultiValueTable.hpp", "MetadataTable.hpp", "SequenceTable.hpp",
    "TableSequence.hpp", "ValueTable.hpp", "detail/BaseTable.hpp",
    "KeyValueTable.hpp", "detail/KeyValueAccess.ipp", "HashedKeyValueStore.hpp",
    "detail/hashed_key_value_store/PublicApi.hpp",
    "detail/hashed_key_value_store/AssignmentProxy.hpp",
    "common/Config.hpp", "common/Connection.hpp", "common/Transaction.hpp",
    "vector/FlatVectorIndex.hpp", "vector/VectorCollection.hpp",
    "vector/VectorExactScan.hpp", "vector/VectorStore.hpp",
    "sync/engine/DirectSyncPeer.hpp", "sync/engine/SelectiveSyncWorker.hpp",
    "sync/engine/SyncEngine.hpp", "sync/engine/SyncNodeSession.hpp",
    "sync/engine/SyncWorker.hpp", "sync/engine/SyncWorkerGuard.hpp",
    "sync/transport/HttpTransport.hpp", "sync/transport/WebSocketTransport.hpp",
    "sync/verified/Node.hpp", "sync/verified/Worker.hpp",
)
# Every public overload on these owners must have a brief. Minimums guard
# against empty/partial extraction; additional overloads are checked too.
OWNERS = {
    "mdbxc::AnyValueTable": 22,
    "mdbxc::AnyValueTypeTag": 1,
    "mdbxc::KeyMultiValueTable": 80,
    "mdbxc::KeyOrderedMultiValueTable": 41,
    "mdbxc::KeyTable": 53,
    "mdbxc::MetadataTable": 47,
    "mdbxc::SequenceTable": 41,
    "mdbxc::TableSequence": 7,
    "mdbxc::ValueTable": 32,
    "mdbxc::BaseTable": 12,
    "mdbxc::KeyValueTable": 100,
    "mdbxc::KeyValueTable::AssignmentProxy": 3,
    "mdbxc::HashedKeyValueStore": 0,  # Primary template; the two layouts implement it.
    "mdbxc::detail::HashedKeyValueStoreAssignmentProxy": 3,
    "mdbxc::detail::HashedKeyValueStorePublicApi": 44,
    "mdbxc::Config": 2,
    "mdbxc::Connection": 39,
    "mdbxc::Transaction": 14,
    "mdbxc::FlatVectorIndex": 7,
    "mdbxc::VectorCollection": 8,
    "mdbxc::VectorExactScan": 7,
    "mdbxc::VectorStore": 9,
    "mdbxc::sync::DirectSyncPeer": 17,
    "mdbxc::sync::SelectiveSyncWorker": 3,
    "mdbxc::sync::SyncEngine": 61,
    "mdbxc::sync::SyncNodeSession": 9,
    "mdbxc::sync::SyncWorker": 12,
    "mdbxc::sync::SyncWorkerGuard": 5,
    "mdbxc::sync::HttpSyncPeer": 15,
    "mdbxc::sync::HttpSyncServer": 2,
    "mdbxc::sync::WebSocketSyncPeer": 15,
    "mdbxc::sync::WebSocketSyncServer": 2,
    "mdbxc::sync::verified::Node": 7,
    "mdbxc::sync::verified::Worker": 2,
    **{f"mdbxc::HashedKeyValueStore<KeyT,ValueT,Hasher,HashedStoreLayout::{kind}>": 3
       for kind in ("LargeValues", "SmallValues")},
}


def text(node):
    return "".join(node.itertext()).strip() if node is not None else ""


def extract(directory, standard):
    inputs = " ".join("include/mdbx_containers/" + path for path in INPUTS)
    config = f"""
INPUT = {inputs}
EXTENSION_MAPPING = ipp=C++
FILE_PATTERNS = *.hpp *.ipp
OUTPUT_DIRECTORY = "{directory.as_posix()}"
PREDEFINED = __cplusplus=20{standard}03L MDBXC_SYNC_ENABLED=1
EXTRACT_ALL = NO
EXTRACT_PRIVATE = NO
HIDE_UNDOC_CLASSES = NO
HIDE_UNDOC_MEMBERS = NO
INHERIT_DOCS = NO
GENERATE_HTML = NO
GENERATE_LATEX = NO
GENERATE_XML = YES
XML_PROGRAMLISTING = NO
QUIET = YES
ALIASES = "thread_safety=@par Thread safety" "complexity=@par Complexity"
"""
    # Isolated inputs intentionally omit cross-reference targets. Check
    # structured member documentation, not the wording of Doxygen warnings.
    result = subprocess.run(["doxygen", "-"], cwd=ROOT, input=config, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        raise SystemExit(result.stdout)
    xml = directory / "xml"
    for path in (*xml.glob("class*.xml"), *xml.glob("struct*.xml")):
        owner = ET.parse(path).find("compounddef")
        name = text(owner.find("compoundname")).replace(" ", "")
        if name in OWNERS:
            yield name, owner


def check_tags(method):
    details = method.find("detaileddescription")
    for kind, prefix in [("param", ""), ("templateparam", "templateparamlist/")]:
        expected = []
        for param in method.findall(prefix + "param"):
            name = text(param.find("declname"))
            # Doxygen keeps simple type parameters in <type>class T</type>
            # but emits a separate <declname> for template-template arguments.
            if not name and kind == "templateparam":
                tokens = text(param.find("type")).split()
                if len(tokens) > 1:
                    name = tokens[-1]
            if name:
                expected.append(name)
        actual = [text(x) for x in details.findall(
            f".//parameterlist[@kind='{kind}']//parametername")]
        if expected != actual:
            yield f"{kind} names: expected {expected}, got {actual}"
    result = text(method.find("type"))
    returns = details.findall(".//simplesect[@kind='return']")
    if result not in ("", "void") or text(method.find("name")).startswith("operator "):
        if len(returns) != 1 or not text(returns[0]):
            yield "missing or ambiguous return value"


def audit(standard):
    counts, errors = {}, []
    with TemporaryDirectory() as work:
        for name, owner in extract(Path(work), standard):
            if not text(owner.find("briefdescription")):
                errors.append(f"{name}: missing class brief")
            # Deleted copy/move operations are not callable overloads. They
            # must not satisfy the floor when a real method disappears.
            members = [member for member in owner.findall("./sectiondef/memberdef[@prot='public']")
                       if not text(member.find("argsstring")).replace(" ", "").endswith("=delete")]
            counts[name] = sum(member.get("kind") == "function" for member in members)
            for member in members:
                if member.get("kind") == "friend":
                    continue
                location = member.find("location")
                field = text(member.find("name"))
                label = f"{location.get('file')}:{location.get('line')}: C++{standard} {name}::{field}"
                if not text(member.find("briefdescription")):
                    errors.append(f"{label}: missing brief")
                elif member.get("kind") == "function":
                    errors.extend(f"{label}: {error}" for error in check_tags(member))
    for name, floor in OWNERS.items():
        count = counts.get(name, 0)
        print(f"C++{standard} {name}: {count} public methods")
        if standard == 11 and name in ("mdbxc::KeyTable", "mdbxc::KeyValueTable",
                                       "mdbxc::KeyMultiValueTable"):
            floor += 12  # Additional compatibility overloads before C++17.
        if standard == 17 and name == "mdbxc::SequenceTable":
            floor += 6  # Optional-returning overloads are C++17-only.
        if name not in counts or count < floor:
            errors.append(f"{name}: found {count} public methods, expected at least {floor}")
    return errors


if __name__ == "__main__":
    failures = audit(11) + audit(17)
    if failures:
        raise SystemExit("\n".join(failures))
