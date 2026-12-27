#pragma once
// M0 冻结：热词词表类型（design-live-v2.md §10.3 FixerRules、§4.3.3、D32）。M2 功能。
// 接口归属：M0（只冻结 GlossaryEntry 结构与函数签名）；实现归工作包 K。CMake 目标 subtitle_core。
//
// - 词表替换：在规整后的 final 文本中，用拼音近似匹配把误识别词替换为 term（误替换风险见 R30）。
// - Whisper prompt：sendToPrompt 的词按最近使用顺序拼成 initial_prompt，总长不超过 maxTokens（约 224，未核实）。
// - 用户词表（设置项 asr/glossary）：parseGlossary 解析「常用词纠正」文本，录制时草稿和定稿都经过替换。
// 线程：纯函数，任意线程。

#include "subtitle/subtitle_types.h"

#include <string>
#include <string_view>
#include <vector>

namespace subtitle {

struct GlossaryEntry {
    std::string term;              // 正确词形（UTF-8）
    std::string pinyinKey;         // 拼音键（无声调、空格分隔）；空 = 由实现按 term 生成
    bool sendToPrompt = true;      // 是否送 Whisper initial_prompt
    std::vector<std::string> wrong{};   // 读音不同、需要逐字指定的误识别写法（如 "优7" → "U17"），整串替换
    int priority = 0;              // 两个词读音相同、长度相同时大的优先（用户自己填的词高于词库）；一样大则都不改
    bool homophones = true;        // false = 只替换 wrong 里写明的写法，不按读音找
};

// 每行一条："传中" = 同音词改成它；"优7=U17"、"宫门，公门=攻门" = 只把等号左边的写法改成右边，
// 不按读音找；两种都要就写两行。
// 没有等号的一行可以用顿号、逗号、分号写多个词。空行、# 开头的行、单个汉字且没有等号的词忽略。
std::vector<GlossaryEntry> parseGlossary(std::string_view text);

// 返回替换次数；text 原地改写。
int applyGlossary(std::string &text, const std::vector<GlossaryEntry> &glossary);
// 同上，并让 words 继续逐字对应 text（时间轴保留）；words 原本就对不上 text 时只改 text。
int applyGlossary(std::string &text, std::vector<Word> &words, const std::vector<GlossaryEntry> &glossary);
// 热词在 pass-1 中缺失（RefineRouting::glossaryMissTriggers 用）：词表某词的拼音在 text 中近似出现但词形不同。
bool glossaryMiss(std::string_view text, const std::vector<GlossaryEntry> &glossary);
std::string buildWhisperPrompt(const std::vector<GlossaryEntry> &glossary, int maxTokens = 224);

} // namespace subtitle
