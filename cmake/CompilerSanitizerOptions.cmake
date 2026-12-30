include(CMakeDependentOption)
include(CheckIncludeFiles)
include(CheckCSourceCompiles)

cmake_dependent_option(
  WITH_VALGRIND_MEMCHECK "Compile with valgrind helpers." OFF
  "NOT WITH_SANITIZE_ADDRESS; NOT WITH_SANITIZE_MEMORY; NOT WITH_SANITIZE_THREAD" OFF
)
cmake_dependent_option(
  WITH_SANITIZE_ADDRESS "Compile with gcc/clang address sanitizer." OFF
  "NOT WITH_VALGRIND_MEMCHECK; NOT WITH_SANITIZE_MEMORY; NOT WITH_SANITIZE_THREAD" OFF
)
cmake_dependent_option(
  WITH_SANITIZE_MEMORY "Compile with gcc/clang memory sanitizer." OFF
  "NOT WITH_VALGRIND_MEMCHECK; NOT WITH_SANITIZE_ADDRESS; NOT WITH_SANITIZE_THREAD" OFF
)
cmake_dependent_option(
  WITH_SANITIZE_THREAD "Compile with gcc/clang thread sanitizer." OFF
  "NOT WITH_VALGRIND_MEMCHECK; NOT WITH_SANITIZE_ADDRESS; NOT WITH_SANITIZE_MEMORY" OFF
)

if(WITH_VALGRIND_MEMCHECK)
  check_include_files(valgrind/memcheck.h FREERDP_HAVE_VALGRIND_MEMCHECK_H)
else()
  unset(FREERDP_HAVE_VALGRIND_MEMCHECK_H CACHE)
endif()

# Stops the configuration if the compiler can not do what a sanitizer option asks for. Without it the
# option would have no effect, and tests that pass would seem to prove more than they do.
function(require_sanitizer NAME)
  if(NOT (CMAKE_COMPILER_IS_CLANG OR CMAKE_COMPILER_IS_GNUCC))
    message(FATAL_ERROR "The ${NAME} sanitizer needs gcc or clang, the compiler is ${CMAKE_C_COMPILER_ID}")
  endif()
  set(CMAKE_REQUIRED_FLAGS "-fsanitize=${NAME}")
  set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=${NAME}")
  check_c_source_compiles("int main(void) { return 0; }" HAVE_SANITIZER_${NAME})
  if(NOT HAVE_SANITIZER_${NAME})
    message(FATAL_ERROR "${CMAKE_C_COMPILER} does not support -fsanitize=${NAME}, or its runtime is missing")
  endif()
endfunction()

# Enable the sanitizer that is asked for
if(WITH_SANITIZE_ADDRESS)
  require_sanitizer(address)
  add_compile_options(-fsanitize=address)
  add_compile_options(-fsanitize-address-use-after-scope)
  add_link_options(-fsanitize=address)
elseif(WITH_SANITIZE_MEMORY)
  require_sanitizer(memory)
  add_compile_options(-fsanitize=memory)
  add_compile_options(-fsanitize-memory-use-after-dtor)
  add_compile_options(-fsanitize-memory-track-origins)
  add_link_options(-fsanitize=memory)
elseif(WITH_SANITIZE_THREAD)
  require_sanitizer(thread)
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
endif()

if(CMAKE_COMPILER_IS_CLANG OR CMAKE_COMPILER_IS_GNUCC)
  option(WITH_NO_UNDEFINED "Add -Wl,--no-undefined" OFF)
  if(WITH_NO_UNDEFINED)
    if(CMAKE_COMPILER_IS_CLANG AND (WITH_SANITIZE_ADDRESS OR WITH_SANITIZE_MEMORY OR WITH_SANITIZE_THREAD))
      # clang links the sanitizer runtime to executables only, the libraries find it at runtime
      message(STATUS "Ignoring WITH_NO_UNDEFINED, it does not work with the sanitizers of clang")
    else()
      add_link_options(-Wl,--no-undefined)
    endif()
  endif()
endif()
