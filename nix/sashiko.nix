{
  lib,
  fetchFromGitHub,
  rustPlatform,
  pkg-config,
  aws-lc,
}:
rustPlatform.buildRustPackage rec {
  pname = "sashiko";
  version = "0.9.3";

  src = fetchFromGitHub {
    owner = "sashiko-dev";
    repo = "sashiko";
    rev = "v.${version}";
    hash = "sha256-bCi0DAr+auODitYQv5lrM/Iuc0c36t5Bh+Mk7Frivgs=";
  };

  cargoHash = "sha256-2HPYRoEmflESycyWtRBzL6/iDEIz62gkbPTeqgcMkZY=";

  nativeBuildInputs = [
    pkg-config
  ];
  buildInputs = [
    aws-lc
  ];
  doCheck = false;

  meta = {
    description = "Agentic code review for the Linux kernel and other critical open-source systems software";
    homepage = "https://sashiko.dev";
    license = lib.meta.getLicenseFromSpdxId "Apache-2.0";
  };
}
