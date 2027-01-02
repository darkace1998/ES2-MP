#include "../src/ship_text.h"
#include <cstdio>
using namespace es2coop;
static int g_fail = 0, g_run = 0;
static void Eq(const std::string& got, const std::string& want, const char* what) {
    ++g_run;
    if (got != want) { ++g_fail; printf("FAIL %s\n  got  %s\n  want %s\n", what, got.c_str(), want.c_str()); }
}
int main() {
    Eq(WithoutExportField("(A=1,Cargo=((X=1),(Y=\"a)b,\")),B=2)", "Cargo"), "(A=1,B=2)", "nested value with quoted brackets");
    Eq(WithoutExportField("(CargoUnits=((X=1)),Cargo=())", "Cargo"), "(CargoUnits=((X=1)))", "longer name kept, last field");
    Eq(WithoutExportField("(Cargo=(1))", "Cargo"), "()", "only field");
    Eq(WithoutExportField("(N=\",Cargo=5\",B=1)", "Cargo"), "(N=\",Cargo=5\",B=1)", "inside a string");
    Eq(WithoutExportField("(N=\"a\\\",Cargo=5\",Cargo=5)", "Cargo"), "(N=\"a\\\",Cargo=5\")", "escaped quote");
    Eq(WithoutExportField("(S=((Ammo=3,I=1),(I=2,Ammo=4)))", "Ammo"), "(S=((I=1),(I=2)))", "every level");
    const std::string a = "(Inventory=(W=((ItemTemplateID=\"coil\",Ammo=5,WasModified=True)),Cargo=((I=1))),Health=0.4)";
    const std::string used = "(Inventory=(W=((ItemTemplateID=\"coil\",Ammo=2,Condition=0.5)),Cargo=()),Health=0.9)";
    const std::string other = "(Inventory=(W=((ItemTemplateID=\"thermo\",Ammo=5)),Cargo=((I=1))),Health=0.4)";
    Eq(ShipKey(a, false), ShipKey(used, false), "ammo, wear, cargo and hull do not make another ship");
    ++g_run; if (ShipKey(a, true) == ShipKey(used, true)) { ++g_fail; puts("FAIL repaired equipment must count after a station visit"); }
    ++g_run; if (ShipKey(a, false) == ShipKey(other, false)) { ++g_fail; puts("FAIL another weapon is another ship"); }
    printf("ship_text: %d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
