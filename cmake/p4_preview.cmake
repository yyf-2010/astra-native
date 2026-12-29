# Keep the supplied board checkout read-only. Adapt the buffer binding in
# the build directory so changes to P4 model geometry still flow into Linux.
function(p4_preview_copy input output kind)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")
  file(READ "${input}" code)
  if(kind STREQUAL "models")
    # The Linux overlay in vendor/ is based on this exact P4 source. Keep
    # one copy of the implementation, including in a source-only checkout.
    # On P4 changes, merge from the verified upstream revision in a local
    # build directory. Never modify the board source or guess at conflicts.
    set(linux_model "${ASTRA_VENDOR}/entities.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${linux_model}")
    set(model_base "12f0ee81f50362b68375243b134aa1ab90d5d1bf1931b0c46f021016489a751f")
    file(SHA256 "${input}" model_digest)
    if(model_digest STREQUAL model_base)
      file(READ "${linux_model}" code)
    else()
      find_package(Git REQUIRED)
      get_filename_component(board_src "${input}" DIRECTORY)
      set(base "${CMAKE_CURRENT_BINARY_DIR}/astra-p4-entities-base.cpp")
      execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${board_src}" show
                        "10bb7a70c482ace9cefe0b88cd9e0c5dd624a132:./entities.cpp"
                      OUTPUT_FILE "${base}" RESULT_VARIABLE result)
      file(SHA256 "${base}" base_digest)
      if(NOT result EQUAL 0 OR NOT base_digest STREQUAL model_base)
        message(FATAL_ERROR "Cannot verify the P4 entity adapter base. Review upstream changes.")
      endif()
      execute_process(COMMAND "${GIT_EXECUTABLE}" merge-file -p "${input}" "${base}" "${linux_model}"
                      OUTPUT_VARIABLE code RESULT_VARIABLE result)
      if(NOT result EQUAL 0)
        message(FATAL_ERROR "P4 entity changes overlap the Linux renderer. Resolve the adapter first.")
      endif()
    endif()
  elseif(kind STREQUAL "registry")
    string(REPLACE "if (dim && n > 64) return false;"
      "if (dim && n > 64) return false;\n        auto staged=variants_;" code "${code}")
    string(REPLACE "} else if (!in.nbt())\n                return false;"
      "} else if (!in.nbt())\n                return false;\n            staged.add(name,i,tmp);" code "${code}")
    string(REPLACE "if (dim) dimension_count_ = n;"
      "if (dim) dimension_count_ = n;\n        variants_=staged;" code "${code}")
    if(NOT code MATCHES "staged.add" OR NOT code MATCHES "variants_=staged")
      message(FATAL_ERROR "P4 registry changed. Verify the entity variant adapter.")
    endif()
  elseif(kind STREQUAL "inventory.hpp")
    string(REPLACE [=[        bool enchanted = false;]=] [=[        bool enchanted = false;
        uint64_t icon_model = 0, icon_option = 0;
        uint64_t equipment_model = 0;
        uint32_t equipment_dye = 0;
        float icon_value = 0;
        bool icon_number = false;]=] code "${code}")
    string(REPLACE [=[class Inventory {]=] [=[struct PreviewSlots;
class Inventory {]=] code "${code}")
    string(REPLACE [=[void render(uint16_t* pixels, int hover = -1, bool show_player = false) const;]=] [=[void render(uint16_t* pixels, int hover = -1, bool show_player = false, PreviewSlots* icons = nullptr) const;]=] code "${code}")
  elseif(kind STREQUAL "inventory.cpp")
    string(REPLACE [=[#include "entities.hpp"]=] [=[#include "entities.hpp"
#include "item_preview.hpp"]=] code "${code}")
    string(REPLACE "case 7: case 42: case 43: case 50: return skip(4);"
      "case 42: return read_equipment_dye(*this,out);\n    case 7: case 43: case 50: return skip(4);" code "${code}")
    string(REPLACE "integer() && sound() && option_string() && option_string()"
      "integer() && sound() && read_equipment_asset(*this,out) && option_string()" code "${code}")
    if(NOT code MATCHES "read_equipment_dye" OR NOT code MATCHES "read_equipment_asset")
      message(FATAL_ERROR "P4 equipment components changed. Verify the equipment adapter.")
    endif()
    string(REPLACE [=[    case 10: case 27: case 35: case 63: case 69: return string();]=] [=[    case 10: return read_icon_tag(*this,out ? &out->icon_model : nullptr,true);
    case 27: case 35: case 63: case 69: return string();]=] code "${code}")
    string(REPLACE [=[    case 17: // custom_model_data
        if (!array(n) || !skip(size_t(n) * 4) || !array(n) || !flags(n) || !array(n)) return false;
        while (n--) if (!string()) return false;
        return array(n) && skip(size_t(n) * 4);]=] [=[    case 17: return read_icon_variant(*this,out); // custom_model_data]=] code "${code}")
    string(REPLACE [=[item_tile(unsigned(item.id))]=] [=[preview_icon(item)]=] code "${code}")
    string(REPLACE [=[struct Canvas {
    uint16_t* pixels;]=] [=[struct Canvas {
    uint16_t* pixels;
    PreviewSlots* icons = nullptr;]=] code "${code}")
    string(REPLACE [=[        if (const auto* tile = preview_icon(item)) {
            for (int i = 0; i < 64; ++i)]=] [=[        if (icons) {
            icons->add(item,x,y,32,32);
        } else if (const auto* tile = preview_icon(item)) {
            for (int i = 0; i < 64; ++i)]=] code "${code}")
    string(REPLACE [=[        if (const auto* tile = preview_icon(item)) {
            for (int r = 0; r < 8; ++r)]=] [=[        if (icons) {
            icons->add(item,c.x,c.y,c.w,c.h);
        } else if (const auto* tile = preview_icon(item)) {
            for (int r = 0; r < 8; ++r)]=] code "${code}")
    string(REPLACE [=[int Inventory::slot_at(int x, int y, bool show_player) const {]=] [=[#include "slot_icons.inc"

int Inventory::slot_at(int x, int y, bool show_player) const {]=] code "${code}")
    string(REPLACE [=[void Inventory::render(uint16_t* pixels, int hover, bool show_player) const {]=] [=[void Inventory::render(uint16_t* pixels, int hover, bool show_player, PreviewSlots* icons) const {]=] code "${code}")
    string(REPLACE [=[    const Canvas screen{pixels};
    if (!expanded) {]=] [=[    const Canvas screen{pixels,icons};
    if (!expanded) {]=] code "${code}")
    if(NOT code MATCHES "slot_icons.inc" OR NOT code MATCHES "icons->add" OR NOT code MATCHES "read_icon_variant" OR NOT code MATCHES "read_icon_tag" OR NOT code MATCHES "preview_icon")
      message(FATAL_ERROR "P4 inventory changed. Verify the item sprite adapter.")
    endif()
  elseif(kind STREQUAL "player.hpp")
    string(REPLACE "    int slot = -1;       // Requested hotbar index 0..8, or -1 for no change."
      "    int slot = -1;       // Requested hotbar index 0..8, or -1 for no change.\n    int only_air = 0;    // For one guarded use, require this exact item and an empty ray."
      code "${code}")
    string(REPLACE "    bool in_water() const { return in_water_; }"
      "    bool in_water() const { return in_water_; }\n    bool using_in_air() const { return using_item_ != 0; }" code "${code}")
    string(REPLACE "uint16_t pressed, PlayReply);" "uint16_t pressed, PlayReply, int only_air);" code "${code}")
  elseif(kind STREQUAL "player.cpp")
    # Reuse the P4 ray after motion, right before the actual interaction.
    string(REPLACE "uint16_t pressed, PlayReply reply) {" "uint16_t pressed, PlayReply reply, int only_air) {" code "${code}")
    string(REPLACE "    const bool dig = keys & attack;"
      "    if (only_air && (hit.state || entity >= 0 || !inventory_ || item_at_(inventory_, slot) != only_air)) return true;\n    const bool dig = keys & attack;" code "${code}")
    string(REPLACE "keys, pressed, reply) &&" "keys, pressed, reply, controls.only_air) &&" code "${code}")
    if(NOT code MATCHES "if \\(only_air &&")
      message(FATAL_ERROR "P4 interaction changed. Verify the air-only guard before building.")
    endif()
  elseif(kind STREQUAL "inventory")
    # The desktop trade panel intentionally has three enlarged hit boxes.
    # Keep P4's exhaustive pixel/edge scan, including its 19x14 requirement
    # for every other slot, and check the three new positions independently.
    string(REPLACE "CHECK(hits == 19 * 14);" [=[
            const bool trade = inv.merchant() && i < 3;
            const int cell_w = trade ? 26 : 19, cell_h = trade ? 18 : 14;
            CHECK(hits == cell_w * cell_h);
            if (trade) CHECK(y == 43 && x == (i == 0 ? 20 : i == 1 ? 72 : 146));
]=] code "${code}")
    string(REPLACE "dy < 14;" "dy < cell_h;" code "${code}")
    string(REPLACE "dx < 19;" "dx < cell_w;" code "${code}")
    string(REPLACE "dx == 18 || dy == 0 || dy == 13" "dx == cell_w-1 || dy == 0 || dy == cell_h-1" code "${code}")
    if(NOT code MATCHES "CHECK\\(hits == cell_w \\* cell_h\\)")
      message(FATAL_ERROR "Review the updated P4 inventory hit box checks.")
    endif()
  elseif(kind STREQUAL "entities")
    # Still test culling two blocks beyond the far plane.
    string(REPLACE "8, 6.9, -34)" "8, 6.9, 6-Renderer::far_clip)" code "${code}")
  elseif(kind STREQUAL "renderer")
    # The far-plane test needs a loaded column at z = 2 + far_clip.
    string(REPLACE "z <= 3; ++z) column(world, 0, z, 1, true)"
                   "z <= int(2+Renderer::far_clip)/16; ++z) column(world, 0, z, 1, true)" code "${code}")
    string(REPLACE "block(world, 8, 0, 42, stone)" "block(world, 8, 0, 2+int(Renderer::far_clip), stone)" code "${code}")
    # At 960x720, row 372 reaches x=-66..49, z=62.42. The captured
    # 7x7 columns end at x=-64 and x=47. Check their real edges, then add
    # two synthetic columns to run the original full-plane assertion intact.
    if(ASTRA_RENDER_SCALE STREQUAL "4")
      string(REPLACE "CHECK(loaded == 49 && world.columns() == 49);" [=[
    CHECK(loaded == 49 && world.columns() == 49);
    frame.draw(renderer,world,-8.5,-59.5,.5);
    for (int x=0;x<w;++x) {
        const double px=-8.5-(x+.5-cx)*1.5/(372+.5-cy);
        CHECK(std::isinf(renderer.depth(x,372)) == (px < -64 || px >= 48));
    }
    for (int chunk : {-5,3}) {
        column(world,chunk,3,24);
        for (int x=16*chunk;x<16*(chunk+1);++x)
            for (int z=48;z<64;++z) block(world,x,-62,z,stone);
    }
    CHECK(world.columns()==51);
]=] code "${code}")
    endif()
  elseif(kind STREQUAL "scene")
    # Input coordinates stay on P4's grid. Framebuffer assertions use physical pixels.
    string(REPLACE "width == 240 ?" "ASTRA_FRAME_WIDTH == 240 ?" code "${code}")
    string(REPLACE "pixels[82 * width + 66]" "pixels[(82 * width + 66)*Renderer::scale]" code "${code}")
    string(REPLACE "Inventory::hotbar_top * width" "Inventory::hotbar_top * width * Renderer::scale" code "${code}")
  endif()
  if(kind MATCHES "^player\\.(cpp|hpp)$")
    # Keep the Linux water/ladder rules on the reviewed input adapter.
    # Refuse to shadow new movement changes from the board project.
    string(SHA256 player_hash "${code}")
    if((kind STREQUAL "player.cpp" AND NOT player_hash STREQUAL "7c674a0e76b213af2a5dfa3925411a86e43d8137419fe95a2a1c47948001f5f4")
        OR (kind STREQUAL "player.hpp" AND NOT player_hash STREQUAL "6050c9bcb58f7f8cb8b38b296f927075c95d5af757ffe279d2fb43e40cebd482"))
      message(FATAL_ERROR "Verify changes to the adapted P4 player before merging water and ladder movement.")
    endif()
    configure_file("${ASTRA_VENDOR}/${kind}" "${output}" COPYONLY)
    return()
  endif()
  if(kind MATCHES "^inventory\\.(cpp|hpp)$")
    # The merchant overlay is applied to the already adapted P4 inventory.
    # A changed upstream inventory must be reviewed before replacing the
    # overlay, just like a changed renderer. Leave the board tree untouched.
    string(SHA256 inventory_hash "${code}")
    if((kind STREQUAL "inventory.cpp" AND NOT inventory_hash STREQUAL "475a932a45ef8b284062414e32848ba3474eea53f00baec79dbdfc359af5f964")
        OR (kind STREQUAL "inventory.hpp" AND NOT inventory_hash STREQUAL "630357be20b8e3f30c6c19dc26611746a7a2b3ed4368d4076b6845abe51fab3e"))
      message(FATAL_ERROR "Verify changes to the adapted P4 inventory before merging the merchant overlay.")
    endif()
    configure_file("${ASTRA_VENDOR}/${kind}" "${output}" COPYONLY)
    return()
  endif()
  file(GENERATE OUTPUT "${output}" CONTENT "${code}")
endfunction()
