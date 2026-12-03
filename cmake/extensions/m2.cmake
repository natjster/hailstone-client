# The M2 models extension (docs/m2-models.md, cmake/Extensions.cmake): models in the M2 format, read from a folder of
# MPQ archives the texture pack names (its m2/assets.txt). The look only, like the glTF model overrides; no model is
# shipped. WMO models will be an extension of their own. -DHAILSTONE_M2=OFF builds without it.
if(ANDROID)
  set(HAILSTONE_M2_DEFAULT OFF)
else()
  set(HAILSTONE_M2_DEFAULT ON)
endif()
option(HAILSTONE_M2 "Build the M2 models extension (docs/m2-models.md)" ${HAILSTONE_M2_DEFAULT})
if(HAILSTONE_M2)
  include(FetchContent)
  # bzip2 (bzip2 licence, BSD-style; THIRD_PARTY.md): MPQ sectors compressed with it (src/assets/mpq/mpq.cpp).
  # Populated only: its library files are built here, with src/assets/mpq/bzip2_glue.c, the only file that includes
  # bzlib.h (which includes <windows.h> on Windows).
  FetchContent_Declare(bzip2
    URL https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz
    URL_HASH SHA256=ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269
    SOURCE_SUBDIR hailstone-headers-only
    SYSTEM)
  FetchContent_MakeAvailable(bzip2)
  add_library(hailstone_bzip2 STATIC
    ${bzip2_SOURCE_DIR}/blocksort.c ${bzip2_SOURCE_DIR}/huffman.c ${bzip2_SOURCE_DIR}/crctable.c
    ${bzip2_SOURCE_DIR}/randtable.c ${bzip2_SOURCE_DIR}/compress.c ${bzip2_SOURCE_DIR}/decompress.c
    ${bzip2_SOURCE_DIR}/bzlib.c src/assets/mpq/bzip2_glue.c)
  target_include_directories(hailstone_bzip2 PRIVATE ${bzip2_SOURCE_DIR})
  # Static: without BZ_EXPORT, bzlib.h on Windows declares its functions as pointers for a DLL loaded by hand.
  target_compile_definitions(hailstone_bzip2 PRIVATE BZ_EXPORT WIN32_LEAN_AND_MEAN NOMINMAX)
  set_target_properties(hailstone_bzip2 PROPERTIES LINKER_LANGUAGE C POSITION_INDEPENDENT_CODE ON)
  target_compile_options(hailstone_bzip2 PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/w,-w>)

  hailstone_add_extension(m2
    SOURCES
      src/assets/mpq/mpq_crypt.cpp
      src/assets/mpq/mpq.cpp
      src/assets/mpq/mpq_archive_set.cpp
      src/assets/blp/blp.cpp
      src/assets/m2/m2.cpp
      src/assets/m2/m2_models.cpp
      src/assets/m2/override_text.cpp
      src/assets/dbc/dbc.cpp
      src/assets/m2/m2_particles.cpp
      src/assets/m2/m2_spells.cpp
      src/game/m2_effects.cpp
      src/game/m2_extension.cpp
    TESTS
      tests/mpq/mpq_test.cpp
      tests/mpq/mpq_archive_set_test.cpp
      tests/blp/blp_test.cpp
      tests/m2/m2_test.cpp
    LIBRARIES hailstone_bzip2)
  # The fuzz tests of its readers (tests/fuzz_assets_test.cpp) and their seeds (tests/m2/m2_test.cpp).
  if(TARGET hailstone_tests)
    target_compile_definitions(hailstone_tests PRIVATE HAILSTONE_HAS_M2=1)
  endif()

  if(NOT ANDROID)
    # mpqdump: lists, finds and extracts the files of an archive folder (docs/m2-models.md "Looking inside").
    add_executable(mpqdump tools/mpqdump.cpp ${HAILSTONE_WIN_MANIFEST})
    target_compile_options(mpqdump PRIVATE ${HAILSTONE_WARNINGS})
    target_link_libraries(mpqdump PRIVATE hailstone_engine)

    # m2items: writes item_visuals.txt from an archive folder's item tables (docs/m2-models.md "Item models").
    add_executable(m2items tools/m2items.cpp ${HAILSTONE_WIN_MANIFEST})
    target_compile_options(m2items PRIVATE ${HAILSTONE_WARNINGS})
    target_link_libraries(m2items PRIVATE hailstone_engine)

    # m2spells: writes spell_visuals.txt from an archive folder's spell tables, and finds spells by name
    # (docs/m2-models.md "Spell effects").
    add_executable(m2spells tools/m2spells.cpp ${HAILSTONE_WIN_MANIFEST})
    target_compile_options(m2spells PRIVATE ${HAILSTONE_WARNINGS})
    target_link_libraries(m2spells PRIVATE hailstone_engine)
  endif()
endif()
