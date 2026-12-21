#include "Templates.h"

#include "cajeta/error/Exception.h"

namespace cajeta {

    namespace {
    const char* const kNamedArgId = "CAJETA_ERROR_NAMED_TEMPLATE_ARGUMENT";
    }

    void refuseNamedTemplateArg(const string& name, const string& where) {
        throw Exception("the named template argument '" + name + ":' is not taken in " + where
                        + "; give the arguments by position there", kNamedArgId);
    }

}
