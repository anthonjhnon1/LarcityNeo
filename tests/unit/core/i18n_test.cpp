#include <array>
#include <string_view>

#include "check.h"
#include "larp/core/i18n.h"

using namespace larp;

TEST(i18n_tags_normalise_separators_encodings_aliases_and_subtags) {
  CHECK(i18n::language_tag("en") == "en");
  CHECK(i18n::language_tag("en-GB") == "en");
  CHECK(i18n::language_tag("en_US.UTF-8") == "en");
  CHECK(i18n::language_tag("de-AT") == "de");
  CHECK(i18n::language_tag("fr-CA") == "fr");
  CHECK(i18n::language_tag("es-ES") == "es");
  CHECK(i18n::language_tag("es_MX.UTF-8") == "es");
  CHECK(i18n::language_tag("pl-PL") == "pl");
  CHECK(i18n::language_tag("pt") == "pt-BR");
  CHECK(i18n::language_tag("pt-BR") == "pt-BR");
  CHECK(i18n::language_tag("pt_BR.UTF-8") == "pt-BR");
  CHECK(i18n::language_tag("ru") == "ru");
  CHECK(i18n::language_tag("ru-RU") == "ru");
  CHECK(i18n::language_tag("ru_RU.UTF-8") == "ru");
  CHECK(i18n::language_tag("tr-TR") == "tr");
  CHECK(i18n::language_tag("ZH_cn.UTF-8@Hans") == "zh-CN");
  CHECK(i18n::language_tag("zh-Hant-TW") == "zh-TW");
  CHECK(i18n::language_tag("zh-HK") == "zh-TW");
  CHECK(i18n::language_tag("  zh-CN  ") == "zh-CN");
  CHECK(!i18n::language_tag("").has_value());
  CHECK(!i18n::language_tag("xx-YY").has_value());
}

TEST(i18n_explicit_overrides_env_and_system_while_auto_uses_system) {
  const std::array<std::string_view, 1> zh = {"zh-CN"};
  const std::array<std::string_view, 1> en = {"en"};
  const std::array<std::string_view, 2> mixed = {"xx_YY.UTF-8", "zh_CN.UTF-8"};
  const std::array<std::string_view, 1> de = {"de-DE"};

  CHECK(i18n::detail::select_tag("en", "zh-CN", zh) == "en");
  CHECK(i18n::detail::select_tag("   ", "zh-CN", en) == "zh-CN");
  CHECK(i18n::detail::select_tag("auto", "en", mixed) == "zh-CN");
  CHECK(i18n::detail::select_tag(std::nullopt, "SYSTEM", de) == "de");
  CHECK(i18n::detail::select_tag("xx-YY", "zh-CN", zh) == "en");
}

TEST(i18n_templates_and_display_width) {
  const std::array<std::string_view, 2> args = {"2133", "3200"};
  CHECK(i18n::detail::format_template("RAM {0} vs {1} {unknown} {9}", args) == "RAM 2133 vs 3200 {unknown} {9}");

  CHECK(i18n::char_width(U'A') == 1);
  CHECK(i18n::char_width(U'中') == 2);
  CHECK(i18n::display_width("hello") == 5);
  CHECK(i18n::display_width("中文ab") == 6);
}

TEST(i18n_set_language_and_lookup) {
  CHECK(i18n::languages().size() == 11);
  i18n::set_language("de");
  CHECK(i18n::language() == "de");
  const auto de_text = i18n::lookup("look.color.black");
  CHECK(de_text.has_value() && !de_text->empty());
  CHECK(i18n::text("no.such.key") == "no.such.key");

  i18n::set_language("en");
  CHECK(i18n::language() == "en");
  CHECK(i18n::text("look.color.black") == "Black");
}
