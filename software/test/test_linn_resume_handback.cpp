// Gate: a RESUME that reaches the LinnStrument app while it is running (the
// config handback after a preset save: PresetEngine step 7 ->
// AppBase::DispatchConfigHandback) must not drop held notes. The app header
// cannot be compiled on the host, so this checks the source: Resume() must
// return early unless a Suspend came first, and Suspend() must arm it.
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

static std::string slurp(const char *path) {
  std::ifstream f(path);
  std::stringstream ss; ss << f.rdbuf();
  return ss.str();
}

static std::string body(const std::string &src, const char *sig) {
  size_t a = src.find(sig);
  if (a == std::string::npos) return "";
  size_t b = src.find("\n}\n", a);
  return src.substr(a, b == std::string::npos ? std::string::npos : b - a);
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "../src/apps/LinnStrumentApp.h";
  const std::string src = slurp(path);
  const std::string resume = body(src, "AppLinnStrument::Resume() {");
  const std::string suspend = body(src, "AppLinnStrument::Suspend() {");
  int fails = 0;
  auto check = [&](bool ok, const char *what) { if (!ok) { ++fails; printf("FAIL %s\n", what); } };
  check(!resume.empty() && !suspend.empty(), "Resume/Suspend bodies found");
  size_t g = resume.find("if (!suspended_) return;");
  size_t r = resume.find("RequestRelease()");
  check(g != std::string::npos && r != std::string::npos && g < r,
        "Resume returns early when not suspended, before RequestRelease");
  check(suspend.find("suspended_ = true;") != std::string::npos, "Suspend arms suspended_");
  check(src.find("bool suspended_ = true;") != std::string::npos,
        "suspended_ starts true so the first Resume runs");
  // A recall must still apply everything Resume applies. PresetEngine's
  // RecallSlot suspends the outgoing app, applies the slot's app data, then
  // sends RESUME; the Linn app's RestoreAppData also arms suspended_ itself, so
  // a RESUME after new settings is never skipped, whatever path delivered them.
  const std::string restore = body(src, "AppLinnStrument::RestoreAppData(");
  check(restore.find("suspended_ = true;") != std::string::npos,
        "RestoreAppData arms suspended_ (new settings must reach the next Resume)");
  check(resume.find("ForceScaling();") != std::string::npos &&
        resume.find("RequestRelease();") != std::string::npos,
        "Resume still applies scaling/opt-out and releases voices");
  const std::string pe = slurp(argc > 2 ? argv[2] : "../src/PresetEngine.cpp");
  size_t sus = pe.find("DispatchAppEvent(APP_EVENT_SUSPEND);");
  size_t app = pe.find("ApplyAppDataFromPreset(capture);");
  size_t res = pe.find("DispatchAppEvent(APP_EVENT_RESUME);", app);
  check(sus != std::string::npos && app != std::string::npos && res != std::string::npos &&
        sus < app && app < res,
        "recall: SUSPEND, then app data applied, then RESUME");
  if (fails) return 1;
  printf("test_linn_resume_handback: ok\n");
  return 0;
}
