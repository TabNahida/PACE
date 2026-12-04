// Named modules cannot export macros: a module user includes <pace/version.hpp> for them and imports the rest.
#include <pace/version.hpp>
import pace.runtime;

bool module_version_matches()
{
    return pace::version() == pace::header_version && pace::header_version.string == PACE_VERSION_STRING
           && pace::header_version.number() == PACE_VERSION_NUMBER;
}
