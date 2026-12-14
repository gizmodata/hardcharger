// The Apache Ranger service definition (src/authz/ranger/servicedef-hardcharger.json) against
// Hardcharger's privileges: every object privilege is an access type of the same name
// (lower case, '_' for ' '), and "all" implies what ALL does, so policies written in Ranger
// Admin mean what the same GRANT would.
#include <gtest/gtest.h>

#include <boost/json.hpp>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

#include "authz/types.hpp"

namespace {

using hardcharger::authz::Privilege;

boost::json::object ServiceDef() {
  std::ifstream in(HARDCHARGER_RANGER_SERVICEDEF);
  std::stringstream text;
  text << in.rdbuf();
  return boost::json::parse(text.str()).as_object();
}

std::string AccessTypeOf(Privilege privilege) {
  std::string name = hardcharger::authz::PrivilegeName(privilege);
  for (char& c : name) c = c == ' ' ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return name;
}

std::set<std::string> Names(const boost::json::array& items) {
  std::set<std::string> names;
  for (const auto& item : items) names.insert(std::string(item.at("name").as_string()));
  return names;
}

}  // namespace

TEST(RangerServiceDef, AccessTypesAreThePrivileges) {
  const auto def = ServiceDef();
  EXPECT_EQ(def.at("name").as_string(), "hardcharger");
  std::set<std::string> expected;
  for (int p = static_cast<int>(Privilege::kSelect); p <= static_cast<int>(Privilege::kAll); p++) {
    expected.insert(AccessTypeOf(static_cast<Privilege>(p)));
  }
  EXPECT_EQ(Names(def.at("accessTypes").as_array()), expected);
}

TEST(RangerServiceDef, AllImpliesEveryPrivilegeButExecute) {
  const auto def = ServiceDef();
  std::set<std::string> implied, others;
  for (const auto& item : def.at("accessTypes").as_array()) {
    const auto& type = item.as_object();
    if (type.at("name").as_string() == "all") {
      for (const auto& grant : type.at("impliedGrants").as_array()) implied.insert(std::string(grant.as_string()));
    } else if (type.at("name").as_string() != "execute") {
      others.insert(std::string(type.at("name").as_string()));
    }
  }
  EXPECT_EQ(implied, others);  // EXECUTE is never part of ALL (types.hpp)
}

TEST(RangerServiceDef, ResourcesFormTheCatalogHierarchy) {
  const auto def = ServiceDef();
  std::set<std::string> ids;
  for (const auto& item : def.at("resources").as_array()) {
    const auto& resource = item.as_object();
    const std::string parent(resource.at("parent").as_string());
    if (!parent.empty()) {
      EXPECT_TRUE(ids.contains(parent)) << resource.at("name").as_string() << " comes before its parent " << parent;
    }
    ids.insert(std::string(resource.at("name").as_string()));
  }
  EXPECT_EQ(ids, (std::set<std::string>{"catalog", "schema", "table", "column", "sequence", "table_function"}));
  EXPECT_EQ(Names(def.at("rowFilterDef").at("resources").as_array()),
            (std::set<std::string>{"catalog", "schema", "table"}));
  EXPECT_EQ(Names(def.at("dataMaskDef").at("resources").as_array()),
            (std::set<std::string>{"catalog", "schema", "table", "column"}));
}

TEST(RangerServiceDef, MaskTransformersNameTheColumn) {
  const auto def = ServiceDef();
  std::set<std::string> without_transformer;
  for (const auto& item : def.at("dataMaskDef").at("maskTypes").as_array()) {
    const auto& mask = item.as_object();
    if (const auto* transformer = mask.if_contains("transformer")) {
      EXPECT_NE(std::string(transformer->as_string()).find("{col}"), std::string::npos) << mask.at("name").as_string();
    } else {
      without_transformer.insert(std::string(mask.at("name").as_string()));
    }
  }
  // As in Ranger's own service definitions: these three are handled by name, not an expression.
  EXPECT_EQ(without_transformer, (std::set<std::string>{"MASK_NULL", "MASK_NONE", "CUSTOM"}));
}
