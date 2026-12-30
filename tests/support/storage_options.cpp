#include <mdbx_containers/KeyValueTable.hpp>

using Format = mdbxc::EncodedMapOptions<11, 22, 1>;
#if defined(MDBXC_NEGATIVE_reference)
using RefMap = mdbxc::KeyValueTable<std::string, std::string, const Format&>;
static_assert(sizeof(RefMap) > 0, "Instantiate the complete map");
#elif defined(MDBXC_NEGATIVE_derived)
struct DerivedPolicy : Format {};
#else
#error Missing negative test selector
#endif
