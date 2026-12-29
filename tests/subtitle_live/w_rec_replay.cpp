#include "subtitle/legacy/recording_health.h"
#include "subtitle/legacy/degrade_controller.h"
#include <algorithm>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace subtitle;
#define CHECK(x) do { if (!(x)) throw std::runtime_error(std::string(#x) + " line " + std::to_string(__LINE__)); } while (false)
struct Event {
    int index;
    RecordingSlot kind;
    int64_t us, lastCaptureUs, tick, last;
    uint64_t skipped;
};
// Exact slot_event index 1..20 from o8-live-SubRec.log (c79f565), lines 100,
// 132..174. Keep every exceptional timestamp/tick, including long pair gaps.
const std::vector<Event> initialO8{
    {1, RecordingSlot::Stale, 0, 0, 0, 0, 0},
    {2, RecordingSlot::Early, 9466635, 9450206, 284, 284, 0},
    {3, RecordingSlot::Lagged, 9833962, 9783327, 295, 293, 1},
    {4, RecordingSlot::Early, 10966466, 10949844, 329, 329, 0},
    {5, RecordingSlot::Lagged, 11333810, 11266536, 340, 338, 1},
    {6, RecordingSlot::Early, 11366408, 11350128, 341, 341, 0},
    {7, RecordingSlot::Lagged, 11666797, 11600486, 350, 348, 1},
    {8, RecordingSlot::Early, 12466447, 12449813, 374, 374, 0},
    {9, RecordingSlot::Lagged, 12667168, 12633258, 380, 378, 1},
    {10, RecordingSlot::Early, 12766622, 12750251, 383, 383, 0},
    {11, RecordingSlot::Lagged, 12933576, 12899529, 388, 386, 1},
    {12, RecordingSlot::Early, 12999809, 12966671, 390, 390, 0},
    {13, RecordingSlot::Lagged, 13066793, 12999809, 392, 390, 1},
    {14, RecordingSlot::Early, 13933290, 13900126, 418, 418, 0},
    {15, RecordingSlot::Lagged, 16033582, 15999260, 481, 479, 1},
    {16, RecordingSlot::Early, 16066338, 16050148, 482, 482, 0},
    {17, RecordingSlot::Lagged, 16366684, 16299579, 491, 489, 1},
    {18, RecordingSlot::Early, 16566345, 16549778, 497, 497, 0},
    {19, RecordingSlot::Lagged, 17200399, 17165853, 516, 514, 1},
    {20, RecordingSlot::Early, 17266185, 17249435, 518, 518, 0},
};

// Exact later o8 burst, including the intervening early and one-slot events.
const std::vector<Event> burstO8{
    {31, RecordingSlot::Lagged, 90927458, 90793252, 2728, 2723, 4},
    {32, RecordingSlot::Lagged, 91209243, 90927458, 2736, 2728, 7},
    {33, RecordingSlot::Early, 91509566, 91508793, 2745, 2746, 0},
    {34, RecordingSlot::Lagged, 92242974, 92158820, 2767, 2765, 1},
    {35, RecordingSlot::Lagged, 92508997, 92275165, 2775, 2769, 5},
    {36, RecordingSlot::Lagged, 92825844, 92525318, 2785, 2776, 8},
    {37, RecordingSlot::Lagged, 93241477, 93058108, 2797, 2791, 5},
};

constexpr Event pc3B1[]{
    {1, RecordingSlot::Early, 11099860, 11082699, 333, 333, 0},
    {2, RecordingSlot::Lagged, 13333452, 13299930, 400, 398, 1},
    {3, RecordingSlot::Early, 15065758, 15049319, 452, 452, 0},
    {4, RecordingSlot::Lagged, 22681618, 22631809, 680, 678, 1},
    {5, RecordingSlot::Early, 23198574, 23182120, 696, 696, 0},
    {6, RecordingSlot::Lagged, 24981264, 24914316, 749, 747, 1},
    {7, RecordingSlot::Early, 27397628, 27381473, 822, 822, 0},
    {8, RecordingSlot::Lagged, 29681349, 29614633, 890, 888, 1},
    {9, RecordingSlot::Early, 30164234, 30147531, 905, 905, 0},
    {10, RecordingSlot::Lagged, 30980559, 30914023, 929, 927, 1},
    {11, RecordingSlot::Early, 32996856, 32980651, 990, 990, 0},
    {12, RecordingSlot::Lagged, 37646803, 37596836, 1129, 1127, 1},
    {13, RecordingSlot::Early, 39796020, 39779446, 1194, 1194, 0},
    {14, RecordingSlot::Lagged, 41545805, 41479750, 1246, 1244, 1},
    {15, RecordingSlot::Early, 41796589, 41779226, 1254, 1254, 0},
    {16, RecordingSlot::Lagged, 45979315, 45912561, 1379, 1377, 1},
    {17, RecordingSlot::Early, 46395514, 46378790, 1392, 1392, 0},
    {18, RecordingSlot::Lagged, 46978871, 46895459, 1409, 1407, 1},
    {19, RecordingSlot::Early, 50294762, 50278156, 1509, 1509, 0},
    {20, RecordingSlot::Lagged, 50544725, 50494799, 1516, 1514, 1},
    {21, RecordingSlot::Early, 50794974, 50778792, 1524, 1524, 0},
    {22, RecordingSlot::Lagged, 51978007, 51912018, 1559, 1557, 1},
    {23, RecordingSlot::Early, 54395043, 54378405, 1632, 1632, 0},
    {24, RecordingSlot::Lagged, 54677966, 54627624, 1640, 1638, 1},
    {25, RecordingSlot::Early, 55195230, 55177877, 1656, 1656, 0},
    {26, RecordingSlot::Lagged, 55945193, 55894608, 1678, 1676, 1},
    {27, RecordingSlot::Early, 56094598, 56077883, 1683, 1683, 0},
    {28, RecordingSlot::Lagged, 56178156, 56094598, 1685, 1683, 1},
    {29, RecordingSlot::Early, 59794324, 59777756, 1794, 1794, 0},
    {30, RecordingSlot::Lagged, 60577431, 60494412, 1817, 1815, 1},
    {31, RecordingSlot::Early, 61393592, 61377453, 1842, 1842, 0},
    {32, RecordingSlot::Lagged, 61977576, 61910262, 1859, 1857, 1},
    {33, RecordingSlot::Early, 62693403, 62676766, 1881, 1881, 0},
    {34, RecordingSlot::Lagged, 62976646, 62893678, 1889, 1887, 1},
    {35, RecordingSlot::Early, 63893931, 63877206, 1917, 1917, 0},
    {36, RecordingSlot::Lagged, 63977576, 63893931, 1919, 1917, 1},
    {37, RecordingSlot::Early, 64993745, 64977301, 1950, 1950, 0},
    {38, RecordingSlot::Lagged, 66077146, 66010287, 1982, 1980, 1},
    {39, RecordingSlot::Early, 66293325, 66276717, 1989, 1989, 0},
    {40, RecordingSlot::Lagged, 66943049, 66893140, 2008, 2006, 1},
    {41, RecordingSlot::Early, 68359877, 68343432, 2051, 2051, 0},
    {42, RecordingSlot::Lagged, 68576973, 68493209, 2057, 2055, 1},
    {43, RecordingSlot::Early, 69592807, 69576592, 2088, 2088, 0},
    {44, RecordingSlot::Lagged, 69976274, 69893508, 2099, 2097, 1},
    {45, RecordingSlot::Early, 71493879, 71475940, 2145, 2145, 0},
    {46, RecordingSlot::Lagged, 71575809, 71493879, 2147, 2145, 1},
    {47, RecordingSlot::Early, 73292327, 73276118, 2199, 2199, 0},
    {48, RecordingSlot::Lagged, 73575472, 73525865, 2207, 2205, 1},
    {49, RecordingSlot::Early, 76892091, 76875199, 2307, 2307, 0},
    {50, RecordingSlot::Lagged, 77075534, 76992090, 2312, 2310, 1},
};

constexpr Event pc3A5[]{
    {1, RecordingSlot::Stale, 0, 0, 0, 0, 0},
    {2, RecordingSlot::Lagged, 136362, 54429, 4, 2, 1},
    {3, RecordingSlot::Early, 20366475, 20350375, 611, 611, 0},
    {4, RecordingSlot::Lagged, 20800104, 20766587, 624, 622, 1},
    {5, RecordingSlot::Early, 21399750, 21383182, 642, 642, 0},
    {6, RecordingSlot::Lagged, 23466802, 23400050, 704, 702, 1},
    {7, RecordingSlot::Early, 24666004, 24649439, 740, 740, 0},
    {8, RecordingSlot::Lagged, 24883169, 24799336, 746, 744, 1},
    {9, RecordingSlot::Early, 25099602, 25083102, 753, 753, 0},
    {10, RecordingSlot::Lagged, 25166872, 25099602, 755, 753, 1},
    {11, RecordingSlot::Early, 26366009, 26349524, 791, 791, 0},
    {12, RecordingSlot::Lagged, 28482970, 28398924, 854, 852, 1},
    {13, RecordingSlot::Early, 29098729, 29082344, 873, 873, 0},
    {14, RecordingSlot::Lagged, 29382841, 29332884, 881, 879, 1},
    {15, RecordingSlot::Early, 30099371, 30082424, 903, 903, 0},
    {16, RecordingSlot::Lagged, 33881680, 33831742, 1016, 1014, 1},
    {17, RecordingSlot::Early, 38798135, 38781185, 1164, 1164, 0},
    {18, RecordingSlot::Lagged, 39647523, 39581500, 1189, 1187, 1},
    {19, RecordingSlot::Early, 42063852, 42047589, 1262, 1262, 0},
    {20, RecordingSlot::Lagged, 43780791, 43730322, 1313, 1311, 1},
    {21, RecordingSlot::Early, 44164121, 44147053, 1325, 1325, 0},
    {22, RecordingSlot::Lagged, 44780241, 44730895, 1343, 1341, 1},
    {23, RecordingSlot::Early, 45397200, 45380782, 1362, 1362, 0},
    {24, RecordingSlot::Lagged, 46047009, 45980583, 1381, 1379, 1},
    {25, RecordingSlot::Early, 46664400, 46647383, 1400, 1400, 0},
    {26, RecordingSlot::Lagged, 47281492, 47196991, 1418, 1416, 1},
    {27, RecordingSlot::Early, 50163259, 50146562, 1505, 1505, 0},
    {28, RecordingSlot::Lagged, 50779662, 50697060, 1523, 1521, 1},
    {29, RecordingSlot::Early, 53596453, 53579624, 1608, 1608, 0},
    {30, RecordingSlot::Lagged, 54045972, 53995954, 1621, 1619, 1},
    {31, RecordingSlot::Early, 55095959, 55079392, 1653, 1653, 0},
    {32, RecordingSlot::Lagged, 55646192, 55579038, 1669, 1667, 1},
    {33, RecordingSlot::Early, 56795498, 56779527, 1704, 1704, 0},
    {34, RecordingSlot::Lagged, 57778725, 57696094, 1733, 1731, 1},
    {35, RecordingSlot::Early, 59695772, 59678850, 1791, 1791, 0},
    {36, RecordingSlot::Lagged, 59779240, 59695772, 1793, 1791, 1},
    {37, RecordingSlot::Early, 60962303, 60944972, 1829, 1829, 0},
    {38, RecordingSlot::Lagged, 61378417, 61312266, 1841, 1839, 1},
    {39, RecordingSlot::Early, 61894991, 61878273, 1857, 1857, 0},
    {40, RecordingSlot::Lagged, 62545496, 62495505, 1876, 1874, 1},
    {41, RecordingSlot::Early, 63294915, 63278201, 1899, 1899, 0},
    {42, RecordingSlot::Lagged, 64278633, 64228482, 1928, 1926, 1},
    {43, RecordingSlot::Early, 71493935, 71477536, 2145, 2145, 0},
    {44, RecordingSlot::Lagged, 71777742, 71727140, 2153, 2151, 1},
    {45, RecordingSlot::Early, 77493766, 77477141, 2325, 2325, 0},
    {46, RecordingSlot::Lagged, 77576856, 77493766, 2327, 2325, 1},
    {47, RecordingSlot::Early, 78493102, 78476832, 2355, 2355, 0},
    {48, RecordingSlot::Lagged, 78576639, 78493102, 2357, 2355, 1},
    {49, RecordingSlot::Early, 82992940, 82976740, 2490, 2490, 0},
    {50, RecordingSlot::Lagged, 83243214, 83159590, 2497, 2495, 1},
};

constexpr Event pc3Zh01[]{
    {1, RecordingSlot::Stale, 0, 0, 0, 0, 0},
    {2, RecordingSlot::Stale, 0, 0, 0, 0, 0},
    {3, RecordingSlot::Stale, 0, 0, 0, 0, 0},
    {4, RecordingSlot::Lagged, 136492, 19956, 4, 1, 2},
    {5, RecordingSlot::Early, 21599979, 21583861, 648, 648, 0},
    {6, RecordingSlot::Lagged, 21867263, 21817039, 656, 654, 1},
    {7, RecordingSlot::Early, 29099039, 29083017, 873, 873, 0},
    {8, RecordingSlot::Lagged, 29482439, 29415973, 884, 882, 1},
    {9, RecordingSlot::Early, 29865596, 29849100, 896, 896, 0},
    {10, RecordingSlot::Lagged, 30566800, 30498936, 917, 915, 1},
    {11, RecordingSlot::Early, 30599274, 30582733, 918, 918, 0},
    {12, RecordingSlot::Lagged, 33982034, 33898616, 1019, 1017, 1},
    {13, RecordingSlot::Early, 34165338, 34149467, 1025, 1025, 0},
    {14, RecordingSlot::Lagged, 41448440, 41397597, 1243, 1241, 1},
    {15, RecordingSlot::Early, 43131497, 43114069, 1294, 1294, 0},
    {16, RecordingSlot::Lagged, 43780895, 43730655, 1313, 1311, 1},
    {17, RecordingSlot::Early, 45163802, 45147203, 1355, 1355, 0},
    {18, RecordingSlot::Lagged, 49780722, 49697441, 1493, 1491, 1},
    {19, RecordingSlot::Early, 51163194, 51146773, 1535, 1535, 0},
    {20, RecordingSlot::Lagged, 51779810, 51730470, 1553, 1551, 1},
    {21, RecordingSlot::Early, 52863694, 52846742, 1586, 1586, 0},
    {22, RecordingSlot::Lagged, 53013193, 52930360, 1590, 1588, 1},
    {23, RecordingSlot::Early, 53163549, 53146409, 1595, 1595, 0},
    {24, RecordingSlot::Lagged, 54046760, 53996136, 1621, 1619, 1},
    {25, RecordingSlot::Early, 55662790, 55646741, 1670, 1670, 0},
    {26, RecordingSlot::Lagged, 56279770, 56212997, 1688, 1686, 1},
    {27, RecordingSlot::Early, 56429692, 56413110, 1693, 1693, 0},
    {28, RecordingSlot::Lagged, 57545823, 57463668, 1726, 1724, 1},
    {29, RecordingSlot::Early, 59796267, 59779241, 1794, 1794, 0},
    {30, RecordingSlot::Lagged, 60145501, 60079001, 1804, 1802, 1},
    {31, RecordingSlot::Early, 60596381, 60578744, 1818, 1818, 0},
    {32, RecordingSlot::Lagged, 61878755, 61828709, 1856, 1854, 1},
    {33, RecordingSlot::Early, 64095425, 64078597, 1923, 1923, 0},
    {34, RecordingSlot::Lagged, 65578303, 65511566, 1967, 1965, 1},
    {35, RecordingSlot::Early, 71194567, 71178349, 2136, 2136, 0},
    {36, RecordingSlot::Lagged, 72277919, 72227457, 2168, 2166, 1},
    {37, RecordingSlot::Early, 76927445, 76911241, 2308, 2308, 0},
    {38, RecordingSlot::Lagged, 77077008, 76994111, 2312, 2310, 1},
    {39, RecordingSlot::Early, 78593298, 78576799, 2358, 2358, 0},
    {40, RecordingSlot::Lagged, 79277135, 79227809, 2378, 2376, 1},
    {41, RecordingSlot::Early, 89692226, 89675501, 2691, 2691, 0},
    {42, RecordingSlot::Lagged, 89842486, 89758892, 2695, 2693, 1},
    {43, RecordingSlot::Early, 91091742, 91075591, 2733, 2733, 0},
    {44, RecordingSlot::Lagged, 91775670, 91708453, 2753, 2751, 1},
    {45, RecordingSlot::Early, 97191480, 97174626, 2916, 2916, 0},
    {46, RecordingSlot::Lagged, 97575001, 97508275, 2927, 2925, 1},
    {47, RecordingSlot::Early, 102090634, 102074005, 3063, 3063, 0},
    {48, RecordingSlot::Lagged, 102274098, 102190633, 3068, 3066, 1},
    {49, RecordingSlot::Early, 123988370, 123971439, 3720, 3720, 0},
    {50, RecordingSlot::Lagged, 124071589, 123988370, 3722, 3720, 1},
};

constexpr Event pc3D2[]{
    {1, RecordingSlot::Stale, 0, 0, 0, 0, 0},
    {2, RecordingSlot::Lagged, 1272488, 1205279, 38, 36, 1},
    {3, RecordingSlot::Early, 3421693, 3405904, 103, 103, 0},
    {4, RecordingSlot::Lagged, 3772535, 3704786, 113, 111, 1},
    {5, RecordingSlot::Early, 6288587, 6271458, 189, 189, 0},
    {6, RecordingSlot::Lagged, 7270941, 7205182, 218, 216, 1},
    {7, RecordingSlot::Early, 11187498, 11171006, 336, 336, 0},
    {8, RecordingSlot::Lagged, 11337622, 11254164, 340, 338, 1},
    {9, RecordingSlot::Early, 14420986, 14403987, 433, 433, 0},
    {10, RecordingSlot::Lagged, 14570288, 14487652, 437, 435, 1},
    {11, RecordingSlot::Early, 19587191, 19570070, 588, 588, 0},
    {12, RecordingSlot::Lagged, 19869611, 19803465, 596, 594, 1},
    {13, RecordingSlot::Early, 23552457, 23535973, 707, 707, 0},
    {14, RecordingSlot::Lagged, 23869864, 23802488, 716, 714, 1},
    {15, RecordingSlot::Early, 26185977, 26169921, 786, 786, 0},
    {16, RecordingSlot::Lagged, 26368708, 26285976, 791, 789, 1},
    {17, RecordingSlot::Early, 29085519, 29068465, 873, 873, 0},
    {18, RecordingSlot::Lagged, 29569061, 29519331, 887, 885, 1},
    {19, RecordingSlot::Early, 29686085, 29669185, 891, 891, 0},
    {20, RecordingSlot::Lagged, 29868744, 29786084, 896, 894, 1},
    {21, RecordingSlot::Early, 30585480, 30569500, 918, 918, 0},
    {22, RecordingSlot::Lagged, 30868765, 30785381, 926, 924, 1},
    {23, RecordingSlot::Early, 31885559, 31868868, 957, 957, 0},
    {24, RecordingSlot::Lagged, 32535302, 32485543, 976, 974, 1},
    {25, RecordingSlot::Early, 40584129, 40568077, 1218, 1218, 0},
    {26, RecordingSlot::Lagged, 41367581, 41300701, 1241, 1239, 1},
    {27, RecordingSlot::Early, 42050759, 42034440, 1262, 1262, 0},
    {28, RecordingSlot::Lagged, 42367492, 42300565, 1271, 1269, 1},
    {29, RecordingSlot::Early, 45416898, 45400572, 1363, 1363, 0},
    {30, RecordingSlot::Lagged, 45566999, 45483564, 1367, 1365, 1},
    {31, RecordingSlot::Early, 46933090, 46916876, 1408, 1408, 0},
    {32, RecordingSlot::Lagged, 47366890, 47317065, 1421, 1419, 1},
    {33, RecordingSlot::Early, 48433117, 48416950, 1453, 1453, 0},
    {34, RecordingSlot::Lagged, 50549520, 50483056, 1516, 1514, 1},
    {35, RecordingSlot::Early, 50566365, 50566119, 1517, 1517, 0},
    {36, RecordingSlot::Lagged, 58549153, 58498370, 1756, 1754, 1},
    {37, RecordingSlot::Early, 59564818, 59549114, 1787, 1787, 0},
    {38, RecordingSlot::Lagged, 73580231, 73530588, 2207, 2205, 1},
    {39, RecordingSlot::Early, 74563858, 74547084, 2237, 2237, 0},
    {40, RecordingSlot::Lagged, 76546949, 76480634, 2296, 2294, 1},
    {41, RecordingSlot::Early, 77296969, 77280707, 2319, 2319, 0},
    {42, RecordingSlot::Lagged, 85279203, 85212007, 2558, 2556, 1},
    {43, RecordingSlot::Early, 85428858, 85412707, 2563, 2563, 0},
    {44, RecordingSlot::Lagged, 86278654, 86211808, 2588, 2586, 1},
    {45, RecordingSlot::Early, 87429296, 87412391, 2623, 2623, 0},
    {46, RecordingSlot::Lagged, 90544955, 90495569, 2716, 2714, 1},
    {47, RecordingSlot::Early, 90794589, 90778668, 2724, 2724, 0},
    {48, RecordingSlot::Lagged, 91277888, 91195408, 2738, 2736, 1},
    {49, RecordingSlot::Early, 91428301, 91411558, 2743, 2743, 0},
    {50, RecordingSlot::Lagged, 93111887, 93061642, 2793, 2791, 1},
};

constexpr Event pc3A4b[]{
    {1, RecordingSlot::Stale, 0, 0, 0, 0, 0},
    {2, RecordingSlot::Lagged, 4148457, 4099113, 124, 122, 1},
    {3, RecordingSlot::Early, 5098150, 5081991, 153, 153, 0},
    {4, RecordingSlot::Lagged, 22679721, 22613021, 680, 678, 1},
    {5, RecordingSlot::Early, 23562946, 23546155, 707, 707, 0},
    {6, RecordingSlot::Lagged, 24480081, 24413395, 734, 732, 1},
    {7, RecordingSlot::Early, 24896723, 24879888, 747, 747, 0},
    {8, RecordingSlot::Lagged, 27979350, 27929111, 839, 837, 1},
    {9, RecordingSlot::Early, 28296693, 28279645, 849, 849, 0},
    {10, RecordingSlot::Lagged, 28679457, 28595908, 860, 858, 1},
    {11, RecordingSlot::Early, 29095919, 29079328, 873, 873, 0},
    {12, RecordingSlot::Lagged, 29679516, 29595532, 890, 888, 1},
    {13, RecordingSlot::Early, 31496914, 31478555, 945, 945, 0},
    {14, RecordingSlot::Lagged, 35944770, 35878582, 1078, 1076, 1},
    {15, RecordingSlot::Early, 39894370, 39878264, 1197, 1197, 0},
    {16, RecordingSlot::Lagged, 40077562, 39994369, 1202, 1200, 1},
    {17, RecordingSlot::Early, 40461695, 40444369, 1214, 1214, 0},
    {18, RecordingSlot::Lagged, 43944128, 43877421, 1318, 1316, 1},
    {19, RecordingSlot::Early, 44293790, 44277088, 1329, 1329, 0},
    {20, RecordingSlot::Lagged, 44577053, 44510312, 1337, 1335, 1},
    {21, RecordingSlot::Early, 45493735, 45477321, 1365, 1365, 0},
    {22, RecordingSlot::Lagged, 45776997, 45710632, 1373, 1371, 1},
    {23, RecordingSlot::Early, 45961228, 45944502, 1379, 1379, 0},
    {24, RecordingSlot::Lagged, 47943765, 47893654, 1438, 1436, 1},
    {25, RecordingSlot::Early, 48693568, 48677338, 1461, 1461, 0},
    {26, RecordingSlot::Lagged, 49076779, 49009967, 1472, 1470, 1},
    {27, RecordingSlot::Lagged, 60038806, 59959159, 1801, 1799, 1},
    {28, RecordingSlot::Lagged, 60472520, 60405141, 1814, 1812, 1},
    {29, RecordingSlot::Early, 63088364, 63071488, 1893, 1893, 0},
    {30, RecordingSlot::Lagged, 63271436, 63188363, 1898, 1896, 1},
    {31, RecordingSlot::Early, 79386218, 79369628, 2382, 2382, 0},
    {32, RecordingSlot::Lagged, 79469691, 79386218, 2384, 2382, 1},
    {33, RecordingSlot::Early, 82952858, 82935879, 2489, 2489, 0},
    {34, RecordingSlot::Lagged, 83069151, 82986191, 2492, 2490, 1},
    {35, RecordingSlot::Early, 98384760, 98367596, 2952, 2952, 0},
    {36, RecordingSlot::Lagged, 98567340, 98484759, 2957, 2955, 1},
    {37, RecordingSlot::Early, 104799994, 104783869, 3144, 3144, 0},
    {38, RecordingSlot::Lagged, 105066935, 105016773, 3152, 3150, 1},
    {39, RecordingSlot::Early, 106266518, 106249971, 3188, 3188, 0},
    {40, RecordingSlot::Lagged, 106867362, 106816739, 3206, 3204, 1},
    {41, RecordingSlot::Early, 107366491, 107349834, 3221, 3221, 0},
    {42, RecordingSlot::Lagged, 107566993, 107483451, 3227, 3225, 1},
    {43, RecordingSlot::Early, 109299627, 109282912, 3279, 3279, 0},
    {44, RecordingSlot::Lagged, 112062526, 111949305, 3362, 3358, 3},
    {45, RecordingSlot::Early, 112795689, 112779736, 3384, 3384, 0},
    {46, RecordingSlot::Lagged, 137176693, 137093350, 4115, 4113, 1},
    {47, RecordingSlot::Early, 137593692, 137576865, 4128, 4128, 0},
    {48, RecordingSlot::Lagged, 138176527, 138126067, 4145, 4143, 1},
    {49, RecordingSlot::Early, 138393236, 138375935, 4152, 4152, 0},
    {50, RecordingSlot::Lagged, 151174917, 151108449, 4535, 4533, 1},
};

struct PauseWindow {
    int64_t pauseUs, resumeUs;
};

constexpr PauseWindow pc3A4bPauseWindows[] = {
    {60008624, 60008792},
    {112010468, 112010708},
    {164008860, 164008975},
};

struct Replay {
    static constexpr int64_t clockOffsetMs = 100000;
    RecordingEvidenceCollector collector;
    RecordingHealthWindow window{DegradeThresholds{}};
    DegradeController controller{DegradeThresholds{}};
    uint64_t frames = 1, drops = 0, peakPairs = 0, peakLoss = 0;
    uint64_t peakPhaseSlipPairs = 0, immediateLagged = 0, unhealthySamples = 0;
    int64_t tick = 0, us = 0, nextSampleUs = 1000000, firstTransitionUs = -1;
    bool baseline = false, o8 = true;
    double cpu = .4;
    const PauseWindow *pauseWindows = nullptr;
    std::size_t nextPause = 0, pauseWindowCount = 0;
    Replay() { collector.reset(1); }
    void setPauseWindows(const PauseWindow *windows, std::size_t count)
    {
        pauseWindows = windows; pauseWindowCount = count;
    }
    void sample(int64_t atUs) {
        const auto now = clockOffsetMs + atUs / 1000;
        collector.advance(now, frames, drops, true);
        LoadSample s; s.nowMs = now; s.hostCpuCores = cpu;
        if (o8 && cpu > .2 && atUs == 13000000) s.hostCpuCores = .0156406;
        s.health.videoFrames = frames; s.health.videoTickDrops = drops;
        auto d = window.evaluate(s, collector.snapshot(), baseline);
        if (d.unhealthy) ++unhealthySamples;
        peakPairs = std::max(peakPairs, d.matchedPairs);
        peakPhaseSlipPairs = std::max(peakPhaseSlipPairs, d.phaseSlipPairs);
        peakLoss = std::max(peakLoss, d.validatedDrops);
        if (auto changed = controller.tick(s, d)) {
            CHECK(changed->second == "rec");
            if (firstTransitionUs < 0) firstTransitionUs = atUs;
            std::cout << "rec at mediaUs=" << atUs << " frames=" << double(d.frames)
                      << " raw=" << double(d.rawDrops) << " validated=" << d.validatedDrops
                      << " pairs=" << d.matchedPairs << " buckets=" << d.lossBuckets
                      << " cpu=" << d.averageCpu << " reason=" << d.reason << '\n';
        }
    }
    void before(int64_t atUs) {
        CHECK(atUs >= us);
        while (true) {
            const bool pauseDue = nextPause < pauseWindowCount && pauseWindows[nextPause].resumeUs <= atUs;
            if (nextSampleUs <= atUs && (!pauseDue || nextSampleUs <= pauseWindows[nextPause].pauseUs)) {
                sample(nextSampleUs); nextSampleUs += 1000000;
            } else if (pauseDue) {
                const auto pauseUs = pauseWindows[nextPause].pauseUs;
                CHECK(pauseUs >= us);
                const auto now = clockOffsetMs + pauseUs / 1000;
                collector.advance(now, frames, drops, false);
                LoadSample s; s.nowMs = now; s.hostCpuCores = cpu;
                s.health.videoFrames = frames; s.health.videoTickDrops = drops;
                window.evaluate(s, collector.snapshot(), false);
                ++nextPause;
            } else break;
        }
    }
    void accept(int64_t atUs, int64_t atTick) {
        before(atUs);
        collector.observe(clockOffsetMs + atUs / 1000, atUs, RecordingSlot::Accept, atTick);
        ++frames; tick = atTick; us = atUs;
        if (frames == 50) {
            if (o8) CHECK(drops == 1); // The startup stale stamp is outside this baseline.
            baseline = true; sample(atUs);
        }
    }
    void event(const Event &e) {
        // Ordinary frames are synthetic, spaced at approximately 30 fps and
        // interpolated to the next logged lastCaptureUs/lastTick anchor. They
        // do not invent exceptional decisions or change the logged events.
        const auto fromTick = tick, fromUs = us;
        for (auto t = fromTick + 1; t <= e.last; ++t)
            accept(fromUs + (e.lastCaptureUs - fromUs) * (t - fromTick) / (e.last - fromTick), t);
        CHECK(tick == e.last);
        CHECK(e.kind != RecordingSlot::Lagged || e.tick - e.last - 1 == int64_t(e.skipped));
        CHECK(e.kind == RecordingSlot::Lagged || e.tick <= e.last);
        before(e.us);
        const RecordingSlotContext context{e.last, e.lastCaptureUs, (e.tick * 1000000 + 15) / 30, 33333};
        collector.observe(clockOffsetMs + e.us / 1000, e.us, e.kind, e.tick, e.skipped, context);
        if (e.kind == RecordingSlot::Lagged && e.skipped == 1) {
            const auto evidence = collector.snapshot();
            CHECK(!evidence.losses.empty() && evidence.losses.back().atMs == clockOffsetMs + e.us / 1000);
            if (evidence.losses.back().validated) ++immediateLagged;
        }
        drops += e.kind == RecordingSlot::Lagged ? e.skipped : 1;
        if (e.kind == RecordingSlot::Lagged) { ++frames; tick = e.tick; }
        us = e.us;
    }
    void tail(int64_t durationUs = 20000000) {
        const auto end = us + durationUs;
        for (int64_t n = 1, from = us, first = tick; from + n * 1000000 / 30 <= end; ++n)
            accept(from + n * 1000000 / 30, first + n);
        before(end); sample(end);
        std::cout << "end mediaUs=" << end << " raw=" << drops << " peakPairs=" << peakPairs
                  << " peakValidated=" << peakLoss << " level=" << int(controller.level()) << '\n';
    }
};

struct Pc3Run {
    const char *name;
    const Event (&events)[50];
    uint64_t immediateLagged;
    const PauseWindow *pauseWindows = nullptr;
    std::size_t pauseWindowCount = 0;
};

void pc3Replay(std::initializer_list<Pc3Run> runs)
{
    uint64_t unhealthySamples = 0;
    bool stayedLive = true;
    for (const auto &run : runs) {
        Replay replay; replay.o8 = false; replay.cpu = .25;
        replay.setPauseWindows(run.pauseWindows, run.pauseWindowCount);
        for (const auto &event : run.events) replay.event(event);
        replay.tail();
        std::cout << run.name << " immediateSingleLagged=" << replay.immediateLagged
                  << " peakPhaseSlipPairs=" << replay.peakPhaseSlipPairs
                  << " unhealthySamples=" << replay.unhealthySamples
                  << " firstTransitionUs=" << replay.firstTransitionUs << '\n';
        CHECK(replay.immediateLagged == run.immediateLagged);
        CHECK(replay.peakPhaseSlipPairs > 0);
        unhealthySamples += replay.unhealthySamples;
        stayedLive &= replay.firstTransitionUs < 0 && replay.controller.level() == DegradeLevel::L0Live;
    }
    CHECK(unhealthySamples == 0 && stayedLive);
}

void fullReplay()
{
    Replay r;
    for (const auto &e : initialO8) r.event(e);
    r.tail();
    CHECK(r.drops == 20);
    CHECK(r.firstTransitionUs < 0 && r.controller.level() == DegradeLevel::L0Live);
    CHECK(r.peakPairs == 9 && r.peakPhaseSlipPairs == 9 && r.peakLoss == 1); // Only the unmatched final early expires.
}

void burstReplay(double cpu)
{
    Replay r; r.cpu = cpu;
    r.event(initialO8.front());
    for (const auto &e : burstO8) r.event(e);
    r.tail();
    CHECK(r.drops == 32 && r.immediateLagged == 0 && r.peakLoss == 31); // startup + 29 large + 1 small + 1 early.
    CHECK(r.peakPairs == 0);
    CHECK((r.firstTransitionUs > 0) == (cpu > .2));
    if (cpu > .2) CHECK(r.firstTransitionUs == 91000000); // First four-slot burst, no sustain delay.
    CHECK(r.controller.level() == (cpu > .2 ? DegradeLevel::L3Deferred : DegradeLevel::L0Live));
}

struct Probe {
    RecordingEvidenceCollector collector;
    RecordingHealthWindow window{DegradeThresholds{}};
    DegradeController controller{DegradeThresholds{}};
    uint64_t raw = 0;
    double cpu;
    explicit Probe(double hostCpu = .4) : cpu(hostCpu) {
        collector.reset(1); for (int ms = 0; ms <= 10000; ms += 1000) sample(ms);
    }
    void event(RecordingSlot kind, int64_t us, int64_t tick, uint64_t skipped,
               int64_t previousUs, int64_t lastTick) {
        const RecordingSlotContext c{lastTick, previousUs, (tick * 1000000 + 15) / 30, 33333};
        collector.observe(us / 1000, us, kind, tick, skipped, c);
        raw += kind == RecordingSlot::Lagged ? skipped : kind == RecordingSlot::Accept ? 0 : 1;
    }
    RecordingHealthDecision sample(int64_t ms) {
        collector.advance(ms, ms * 30 / 1000, raw, true);
        LoadSample s; s.nowMs = ms; s.hostCpuCores = cpu;
        auto d = window.evaluate(s, collector.snapshot(), true);
        controller.tick(s, d); return d;
    }
};

void laggedOnly()
{
    Probe probe(.25);
    RecordingHealthDecision decision;
    const auto deadlineMs = 5000 + DegradeThresholds{}.recWindowMs;
    for (int64_t elapsed = 0; elapsed <= deadlineMs; elapsed += 1500) {
        const auto atMs = 10100 + elapsed, tick = atMs * 30 / 1000;
        probe.event(RecordingSlot::Lagged, atMs * 1000, tick, 1, atMs * 1000 - 50000, tick - 2);
        decision = probe.sample(atMs);
        if (elapsed <= 5000) CHECK(decision.validatedDrops == 0);
        if (decision.unhealthy) break;
    }
    CHECK(decision.unhealthy && std::string(decision.reason) == "sustained_loss");
    CHECK(probe.controller.level() == DegradeLevel::L3Deferred);
}

void bidirectionalPair()
{
    Probe paired;
    paired.event(RecordingSlot::Lagged, 10100000, 303, 1, 10050000, 301);
    CHECK(paired.sample(12000).validatedDrops == 0);
    paired.event(RecordingSlot::Early, 13100000, 393, 0, 13084000, 393);
    const auto decision = paired.sample(13100);
    CHECK(decision.phaseSlipPairs == 1 && decision.matchedPairs == 1 && decision.validatedDrops == 0);
    CHECK(paired.sample(20100).phaseSlipPairs == 1);

    Probe expired;
    expired.event(RecordingSlot::Lagged, 10100000, 303, 1, 10050000, 301);
    expired.event(RecordingSlot::Early, 15101000, 453, 0, 15085000, 453);
    CHECK(expired.sample(15101).validatedDrops == 1);
    CHECK(expired.sample(20102).validatedDrops == 1);
    const auto evidence = expired.collector.snapshot();
    CHECK(evidence.losses.size() == 2);
    CHECK(evidence.losses[0].atMs == 10100 && evidence.losses[0].validated == 1 && !evidence.losses[0].pairs);
    CHECK(evidence.losses[1].atMs == 15101 && evidence.losses[1].validated == 1 && !evidence.losses[1].pairs);
}

void staleNotForgiven()
{
    Probe probe;
    probe.event(RecordingSlot::Stale, 10100000, 303, 0, 10100000, 303);
    CHECK(probe.sample(10100).validatedDrops == 1);
    probe.event(RecordingSlot::Lagged, 10166800, 305, 1, 10100000, 303);
    probe.event(RecordingSlot::Early, 10190000, 306, 0, 10173500, 306);
    const auto decision = probe.sample(11000);
    CHECK(decision.validatedDrops == 1 && decision.phaseSlipPairs == 1 && decision.matchedPairs == 1);
}

void multiSlotNoPair()
{
    Probe probe;
    probe.event(RecordingSlot::Early, 10099900, 303, 0, 10083900, 303);
    probe.event(RecordingSlot::Lagged, 10200000, 306, 2, 10099900, 303);
    const auto decision = probe.sample(10200);
    CHECK(decision.largestBurst == 2 && decision.validatedDrops == 3 && decision.matchedPairs == 0);
    const auto evidence = probe.collector.snapshot();
    CHECK(evidence.losses.size() == 2 && evidence.losses[0].validated == 1 && evidence.losses[1].validated == 2);
    probe.event(RecordingSlot::Lagged, 10266800, 308, 1, 10200000, 306);
    CHECK(probe.sample(11000).phaseSlipPairs == 0);
}

void unpairedLagged()
{
    Probe p;
    p.event(RecordingSlot::Lagged, 10100000, 303, 1, 10050000, 301);
    p.event(RecordingSlot::Lagged, 10200000, 306, 1, 10150000, 304);
    CHECK(!p.sample(11000).unhealthy);
    p.event(RecordingSlot::Lagged, 11100000, 333, 1, 11050000, 331);
    CHECK(p.sample(12000).validatedDrops == 0);
    CHECK(p.sample(16100).validatedDrops == 2);
    const auto d = p.sample(16101);
    CHECK(d.validatedDrops == 3 && d.lossBuckets == 2 && d.matchedPairs == 0 && d.unhealthy);
}

void unmatched()
{
    for (auto kind : {RecordingSlot::Early, RecordingSlot::Stale}) {
        Probe p;
        for (int tick : {303, 306, 336}) {
            const auto us = (int64_t(tick) * 1000000 + 15) / 30 - 100;
            p.event(kind, us, tick, 0, kind == RecordingSlot::Early ? us - 16000 : us, tick);
        }
        // Even boundary-qualified early candidates expire; nothing here pairs.
        CHECK(p.sample(14000).validatedDrops == (kind == RecordingSlot::Early ? 0u : 3u));
        auto d = p.sample(16200);
        CHECK(d.validatedDrops == 3 && d.lossBuckets == 2 && d.matchedPairs == 0 && d.unhealthy);
    }
}

void phaseBounds()
{
    for (int64_t delay : {5000000, 5001000}) {
        Probe p;
        p.event(RecordingSlot::Early, 10099900, 303, 0, 10083900, 303);
        p.event(RecordingSlot::Accept, 11000000, 330, 0, 10966000, 329);
        const auto lagUs = 10099900 + delay;
        const auto lagTick = (lagUs * 30 + 500000) / 1000000;
        p.event(RecordingSlot::Lagged, lagUs, lagTick, 1, lagUs - 40000, lagTick - 2);
        const auto d = p.sample(lagUs / 1000);
        CHECK(d.phaseSlipPairs == (delay == 5000000 ? 1u : 0u));
        CHECK(d.validatedDrops == (delay == 5000000 ? 0u : 1u));
        CHECK(p.sample(lagUs / 1000 + 5001).validatedDrops == (delay == 5000000 ? 0u : 1u));
    }
    // A stale rejection or another early rejection breaks the first cycle. (Pre-R1 only.)
    for (auto intervening : {RecordingSlot::Stale, RecordingSlot::Early}) {
        Probe p;
        p.event(RecordingSlot::Early, 10090000, 303, 0, 10074000, 303);
        const bool stale = intervening == RecordingSlot::Stale;
        p.event(intervening, 10099900, 303, 0, stale ? 10099900 : 10090000, 303);
        p.event(RecordingSlot::Lagged, 10166800, 305, 1, 10099900, 303);
        if (!stale) p.event(RecordingSlot::Lagged, 10233400, 307, 1, 10166800, 305);
        const auto d = p.sample(13000);
        CHECK(d.phaseSlipPairs == (stale ? 1u : 2u) && d.validatedDrops == (stale ? 1u : 0u));
    }
    // No cancellation for backwards-slot stamps, non-boundary candidates (pre-R1 only), or
    // a long capture gap disguised as a single skipped scheduler slot.
    for (bool backwards : {true, false}) {
        Probe p;
        p.event(RecordingSlot::Early, 10099900, 303, 0, 10083900, backwards ? 304 : 303);
        p.event(RecordingSlot::Lagged, 10166800, 305, 1, backwards ? 10110000 : 10000000, 303);
        const auto d = p.sample(13000);
        CHECK(d.phaseSlipPairs == 0 && d.validatedDrops == 1);
        CHECK(p.sample(15200).validatedDrops == 2);
    }
    for (uint64_t skipped : {2, 4, 8}) {
        Probe p;
        p.event(RecordingSlot::Early, 10099900, 303, 0, 10083900, 303);
        p.event(RecordingSlot::Lagged, 10400000, 312, skipped, 10110000, 311 - skipped);
        const auto d = p.sample(13000);
        CHECK(d.phaseSlipPairs == 0 && d.validatedDrops == skipped + 1);
        CHECK(d.unhealthy == (skipped >= 4));
    }
}

void pairRate()
{
    // Exercise pathological dense evidence independently of capture scheduling.
    // The guard must still work when accepted throughput falls below 240.
    for (int period : {33333, 33367}) for (double cpu : {.4, .2}) {
        const auto limit = uint64_t(10000000.0 / period / 3);
        for (const auto pairs : {limit, limit + 1}) {
            RecordingHealthWindow window{DegradeThresholds{}};
            RecordingEvidence e; e.generation = 1; e.running = true; e.nominalPeriodUs = period;
            LoadSample s; s.hostCpuCores = cpu;
            CHECK(!window.evaluate(s, e, true).unhealthy);
            for (uint64_t i = 0; i < pairs; ++i) {
                RecordingLoss loss; loss.atMs = 500 + (i % 10) * 1000;
                loss.raw = 2; loss.pairs = loss.phaseSlipPairs = 1;
                e.losses.push_back(loss);
            }
            s.nowMs = e.observedMs = 10000; e.frames = 200; e.rawDrops = 2 * pairs;
            const auto d = window.evaluate(s, e, true);
            CHECK(d.phaseSlipPairs == pairs && d.matchedPairs == pairs);
            CHECK(d.rateLimitedPairs == (pairs > limit ? pairs : 0));
            CHECK(d.validatedDrops == d.rateLimitedPairs);
            CHECK(d.unhealthy == (pairs > limit && cpu > .2));
            if (d.unhealthy) CHECK(std::string(d.reason) == "pair_rate");
            CHECK(window.evaluate(s, e, true).validatedDrops == d.validatedDrops);
            s.nowMs = e.observedMs = 21000; e.frames = 530;
            CHECK(!window.evaluate(s, e, true).unhealthy); // Old pairs age out.
        }
    }
}

int main(int argc, char **argv) {
    try {
        CHECK(argc == 2); const std::string name = argv[1];
        if (name == "o8_full") fullReplay();
        else if (name == "o8_burst") burstReplay(.4);
        else if (name == "cpu_gate") { burstReplay(.2); burstReplay(.1); burstReplay(0); }
        else if (name == "pc3_t24_b1") pc3Replay({{"b1-t2-baseline-30m", pc3B1, 0}});
        else if (name == "pc3_t24_multi") pc3Replay({{"a5-t1-stream-10m", pc3A5, 0}, {"c-zh01", pc3Zh01, 0},
                                                   {"d2-u2-1core-5m", pc3D2, 0},
                                                   {"a4b-u3-pause", pc3A4b, 0, pc3A4bPauseWindows, 3}});
        else if (name == "lagged_only") laggedOnly();
        else if (name == "bidirectional_pair") bidirectionalPair();
        else if (name == "stale_not_forgiven") staleNotForgiven();
        else if (name == "multi_slot_no_pair") multiSlotNoPair();
        else if (name == "unpaired_lagged") unpairedLagged();
        else if (name == "unmatched") unmatched();
        else if (name == "phase_bounds") phaseBounds();
        else if (name == "pair_rate") pairRate();
        else CHECK(false);
    } catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
