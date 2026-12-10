#include "PaddleDocLayoutPluginRegistry.h"

const IPaddleDocLayoutPlugin& ResolvePaddleDocLayoutPlugin(LayoutModelFamily family)
{
    switch (family) {
    case LayoutModelFamily::PPDocLayoutV4:
        return GetPaddleDocLayoutV4Plugin();
    case LayoutModelFamily::PPDocLayoutV3:
        return GetPaddleDocLayoutV3Plugin();
    case LayoutModelFamily::PPDocLayoutV2:
        return GetPaddleDocLayoutV2Plugin();
    case LayoutModelFamily::Auto:
    case LayoutModelFamily::Unknown:
    default:
        return GetPaddleDocLayoutLegacyPlugin();
    }
}
