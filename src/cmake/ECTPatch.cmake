# Local fixes to the vendored dependencies.
#
# libpng and mozjpeg are git submodules, so a fix to one of them cannot be
# committed here -- the change lives inside the submodule and is lost the next
# time it is checked out or updated. Patches under src/patches/<dep>/ are
# committed to this repository instead and applied to the dependency at
# configure time, in filename order.
#
# Applying is idempotent: a patch that is already in the tree is detected and
# skipped, so reconfiguring, or working in a tree someone patched by hand, does
# not fail or apply anything twice.
#
# These are a holding measure. Each patch says what it fixes and where it was
# reported; delete it once the submodule pointer moves past the upstream fix,
# and the next configure will simply find nothing to do.

function(ect_apply_patches dep source_dir patch_dir)
  if(NOT IS_DIRECTORY "${patch_dir}")
    return()
  endif()
  file(GLOB patches "${patch_dir}/*.patch")
  list(SORT patches)
  if(NOT patches)
    return()
  endif()
  # Re-run configure when a patch is added, edited or removed.
  set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND
               PROPERTY CMAKE_CONFIGURE_DEPENDS ${patches})

  if(NOT IS_DIRECTORY "${source_dir}")
    message(WARNING "Patches for ${dep} cannot be applied: ${source_dir} is missing. "
                    "Run: git submodule update --init --recursive")
    return()
  endif()

  find_package(Git QUIET)
  find_program(ECT_PATCH_EXECUTABLE patch)

  foreach(patch ${patches})
    get_filename_component(name "${patch}" NAME)

    # Already in the tree? Reverse-applying it cleanly is the test.
    if(GIT_FOUND)
      execute_process(COMMAND "${GIT_EXECUTABLE}" apply --reverse --check "${patch}"
                      WORKING_DIRECTORY "${source_dir}"
                      RESULT_VARIABLE reverse_ok
                      OUTPUT_QUIET ERROR_QUIET)
      if(reverse_ok EQUAL 0)
        message(STATUS "Patch ${dep}/${name}: already applied")
        continue()
      endif()
    endif()

    set(applied FALSE)
    if(GIT_FOUND)
      execute_process(COMMAND "${GIT_EXECUTABLE}" apply "${patch}"
                      WORKING_DIRECTORY "${source_dir}"
                      RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
      if(rc EQUAL 0)
        set(applied TRUE)
      endif()
    endif()
    if(NOT applied AND ECT_PATCH_EXECUTABLE)
      # -N makes an already-applied patch a no-op rather than a prompt, which
      # covers the case where git is unavailable and the reverse check above
      # never ran (a source tarball rather than a clone).
      execute_process(COMMAND "${ECT_PATCH_EXECUTABLE}" -p1 -N -s -i "${patch}"
                      WORKING_DIRECTORY "${source_dir}"
                      RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)
      if(rc EQUAL 0)
        set(applied TRUE)
      endif()
    endif()

    if(applied)
      message(STATUS "Patch ${dep}/${name}: applied")
    else()
      message(WARNING
        "Patch ${dep}/${name} did not apply. The build will continue against an "
        "unpatched ${dep}; see the patch header for what that costs. If the fix "
        "has landed upstream the patch is obsolete and can be deleted.")
    endif()
  endforeach()
endfunction()
