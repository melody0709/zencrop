#pragma once

#include "PaddleDocLayoutPlugin.h"

// Returns the singleton plugin handling `family` (falls back to the Legacy
// plugin for LayoutModelFamily::Unknown or any unregistered family).
const IPaddleDocLayoutPlugin& ResolvePaddleDocLayoutPlugin(LayoutModelFamily family);

// Individual plugin accessors (internal to zencrop_ocr layout module).
const IPaddleDocLayoutPlugin& GetPaddleDocLayoutV4Plugin();
const IPaddleDocLayoutPlugin& GetPaddleDocLayoutV3Plugin();
const IPaddleDocLayoutPlugin& GetPaddleDocLayoutV2Plugin();
const IPaddleDocLayoutPlugin& GetPaddleDocLayoutLegacyPlugin();
