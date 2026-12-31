// 中文拼音键生成（M3 / P2-3 模糊音归一化）
// 文件名 -> "全拼|首字母|多音组合" 变体串（\x1f 分隔，控制字符不可输入，
// 变体间不会产生跨界误匹配）。仅含 CJK 的名字生成，否则返回空串。
// 模糊音（z↔zh c↔ch s↔sh n↔l f↔h）通过 pinyin_normalize() 在索引期与查询期
// 同步归一化，避免索引期笛卡尔积膨胀。
#pragma once

#include <string>
#include <string_view>

namespace kysearch {

// 模糊音归一化：ASCII 小写化，并将 zh→z、ch→c、sh→s、l→n、h→f
std::string pinyin_normalize(std::string_view s);

// 例：手机001.jpg -> "souji001.jpg\x1fsj001.jpg"（多音字会追加更多变体）
std::string pinyin_key(const std::string& utf8_name);

}  // namespace kysearch
