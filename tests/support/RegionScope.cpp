#include "RegionScope.hpp"

bool RegionPolicy::restricted() {
    return RegionScope::s_restricted.load();
}
