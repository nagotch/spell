{
  description = "spell compiler devShell";

  inputs.nixpkgs.url = "github:nixos/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
    in
    {
      # spell 本体と spell-lsp。asm-post と prelude.sp は実行ファイル相対で探すため、
      # バイナリと同じ $out/bin へ一緒に入れる。
      packages.${system}.default = pkgs.stdenv.mkDerivation {
        pname = "spell";
        version = "0.1.0";
        src = ./.;

        enableParallelBuilding = true;

        nativeBuildInputs = [ pkgs.makeWrapper ];

        buildPhase = ''
          runHook preBuild
          # runtime.ll は AtCoder に合わせて Clang 21 で作る。
          # asm-post のブートストラップに使う cc は stdenv の GCC を使う。
          make -C src -j"$NIX_BUILD_CORES" CLANG=${pkgs.llvmPackages_21.clang}/bin/clang
          runHook postBuild
        '';

        installPhase = ''
          mkdir -p $out/bin
          cp src/spell src/spell-lsp src/asm-post src/prelude.sp src/runtime.ll $out/bin/
          cp -r src/std $out/bin/std
          cp tools/nasm2gas.py $out/bin/
          sed -i "1s|.*|#!${pkgs.python3}/bin/python3|" $out/bin/nasm2gas.py
          chmod +x $out/bin/nasm2gas.py
          # 既定の LLVM バックエンドには、runtime.ll を作ったのと同じ clang と lld を使う。
          # 先頭に足すのは clang と ld.lld だけで、--backend=asm が呼ぶ cc は利用者のものを
          # 優先する。無ければ末尾の GCC を使う（clang は生成したアセンブリを受け付けない）
          mkdir -p $out/libexec/spell
          ln -s ${pkgs.llvmPackages_21.clang}/bin/clang $out/libexec/spell/clang
          ln -s ${pkgs.llvmPackages_21.lld}/bin/ld.lld $out/libexec/spell/ld.lld
          wrapProgram "$out/bin/spell" --prefix PATH : "$out/libexec/spell" \
            --suffix PATH : "${pkgs.stdenv.cc}/bin"
        '';
      };

      devShells.${system}.default = pkgs.mkShell {
        packages = with pkgs; [
          gcc
          gnumake
          clang-tools
          python3
          bear
          llvmPackages_21.clang
          llvmPackages_21.lld
        ];

        shellHook = ''
        '';
      };
    };
}
