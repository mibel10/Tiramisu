// tiramisu/tests/test_fna3d_host_persist.cpp
// Regression guard for the Celeste FNA present-path fix: the host-device
// registration in the FNA3D D3D11 driver must be PERSISTENT, not one-shot.
// A game that recreates its GraphicsDevice (GraphicsDeviceManager.
// ApplyChanges during startup, device reset) must land on the host
// swapchain on EVERY FNA3D_CreateDevice, never on a stock-path swapchain
// (garbage-HWND swapchain -> AV on the console, see main.cpp).
//
// Why a source-level guard: the D3D11 driver is Windows-only (it needs
// d3d11.h/dxgi.h and the host swapchain), so its TakeHostDevice cannot be
// unit-tested on the Linux gate host. This test parses the real driver
// source and asserts the invariant directly: D3D11_INTERNAL_TakeHostDevice
// must copy the pending registration out WITHOUT calling
// FNA3D_D3D11_ClearHostDevice (the registration lives until
// FNA3D_D3D11_ClearHostDevice is called explicitly at game exit).
// If someone reintroduces the one-shot consumption, this test fails.
//
// Usage:
//   test_fna3d_host_persist <path-to-FNA3D_Driver_D3D11.c> <path-to-FNA3D.h>
// Exit 0 on pass, 1 on failure (prints the offending evidence).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <fstream>
#include <sstream>

namespace {

bool read_file(const char* path, std::string& out) {
  std::ifstream in(path);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  out = ss.str();
  return true;
}

// Extract the body of a function (from the opening '{' after the given
// signature marker to its matching '}'). Returns false if not found.
bool extract_function_body(const std::string& src, const std::string& sig,
                           std::string& body) {
  const size_t start = src.find(sig);
  if (start == std::string::npos) return false;
  const size_t brace = src.find('{', start);
  if (brace == std::string::npos) return false;
  int depth = 0;
  for (size_t i = brace; i < src.size(); ++i) {
    if (src[i] == '{') ++depth;
    if (src[i] == '}') {
      --depth;
      if (depth == 0) {
        body = src.substr(brace, i - brace + 1);
        return true;
      }
    }
  }
  return false;
}

int failures = 0;

void check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++failures;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr,
                 "usage: %s <FNA3D_Driver_D3D11.c> <FNA3D.h>\n", argv[0]);
    return 2;
  }
  std::string driver, header;
  if (!read_file(argv[1], driver)) {
    std::fprintf(stderr, "cannot read %s\n", argv[1]);
    return 2;
  }
  if (!read_file(argv[2], header)) {
    std::fprintf(stderr, "cannot read %s\n", argv[2]);
    return 2;
  }

  // 1. TakeHostDevice must exist and must NOT clear the registration.
  std::string take_body;
  const bool found_take = extract_function_body(
      driver, "D3D11_INTERNAL_TakeHostDevice", take_body);
  check(found_take, "D3D11_INTERNAL_TakeHostDevice exists");
  if (found_take) {
    check(take_body.find("FNA3D_D3D11_ClearHostDevice") == std::string::npos,
          "TakeHostDevice does NOT call FNA3D_D3D11_ClearHostDevice "
          "(registration is persistent, not one-shot)");
    check(take_body.find("g_hostDevice") != std::string::npos &&
              take_body.find("g_hostSwapchain") != std::string::npos,
          "TakeHostDevice still hands out the host device/swapchain");
  }

  // 2. The public SetHostDevice doc must describe a persistent
  // registration (not one-shot), so a future reader does not re-add the
  // consumption thinking it is the contract.
  check(header.find("persistent") != std::string::npos &&
            header.find("FNA3D_D3D11_SetHostDevice") != std::string::npos,
        "FNA3D.h documents the host-device registration as persistent");
  // The old one-shot contract must be gone from the SetHostDevice doc
  // block (the comment that precedes the FNA3D_D3D11_SetHostDevice
  // declaration, starting at "pre-registers a host D3D11").
  {
    const size_t doc_start = header.find("pre-registers a host D3D11");
    const size_t decl = header.find("FNA3D_D3D11_SetHostDevice", doc_start);
    bool one_shot_in_doc = false;
    if (doc_start != std::string::npos && decl != std::string::npos) {
      const std::string docblock =
          header.substr(doc_start, decl - doc_start);
      one_shot_in_doc =
          docblock.find("one-shot") != std::string::npos;
    }
    check(!one_shot_in_doc,
          "FNA3D.h SetHostDevice doc no longer says one-shot");
  }

  std::printf("%s\n", failures == 0 ? "test_fna3d_host_persist: ALL PASS"
                                    : "test_fna3d_host_persist: FAILURES");
  return failures == 0 ? 0 : 1;
}
