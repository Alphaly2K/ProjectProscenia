plugins {
    id("com.android.application")
}

android {
    namespace = "com.tyranor.runtime.proscenia"
    compileSdk = 34
    ndkVersion = "29.0.14206865"

    defaultConfig {
        applicationId = "com.tyranor.runtime.proscenia"
        minSdk = 26
        targetSdk = 34
        versionCode = 1
        versionName = "0.1.0"

        val leanClrDir = project.findProperty("prosceniaLeanClrDir") as String?
        val leanClrBuildDir = project.findProperty("prosceniaLeanClrBuildDir") as String?
        val bcdecDir = project.findProperty("prosceniaBcdecDir") as String?
        val crunchDir = project.findProperty("prosceniaCrunchDir") as String?
        val stbDir = project.findProperty("prosceniaStbDir") as String?
        val purismDir = project.findProperty("prosceniaPurismDir") as String?
        val purismBuildDir = project.findProperty("prosceniaPurismBuildDir") as String?
        val hasLeanClr = !leanClrDir.isNullOrBlank() && !leanClrBuildDir.isNullOrBlank()

        if (hasLeanClr) {
            // Match prebuilt single-ABI libleanclr.a.
            ndk {
                abiFilters += "arm64-v8a"
            }
        }

        externalNativeBuild {
            cmake {
                targets += "proscenia_tyranor_jni"
                val cmakeArgs = mutableListOf(
                    "-DPROSCENIA_BUILD_TESTS=OFF",
                    "-DPROSCENIA_BUILD_TOOLS=OFF",
                    "-DPROSCENIA_ENABLE_METAL=OFF",
                    "-DPROSCENIA_ENABLE_GLES=ON",
                    "-DPROSCENIA_ENABLE_AVAUDIO=OFF",
                    "-DPROSCENIA_ENABLE_AAUDIO=ON",
                    "-DPROSCENIA_ENABLE_OPUS=OFF",
                    "-DPROSCENIA_ENABLE_TYRANOR_COMPAT=ON",
                )
                if (hasLeanClr) {
                    cmakeArgs += "-DPROSCENIA_LEANCLR_DIR=$leanClrDir"
                    cmakeArgs += "-DPROSCENIA_LEANCLR_BUILD_DIR=$leanClrBuildDir"
                }
                if (!bcdecDir.isNullOrBlank()) cmakeArgs += "-DPROSCENIA_BCDEC_DIR=$bcdecDir"
                if (!crunchDir.isNullOrBlank()) cmakeArgs += "-DPROSCENIA_CRUNCH_DIR=$crunchDir"
                if (!stbDir.isNullOrBlank()) cmakeArgs += "-DPROSCENIA_STB_DIR=$stbDir"
                if (!purismDir.isNullOrBlank() && !purismBuildDir.isNullOrBlank()) {
                    cmakeArgs += "-DPROSCENIA_PURISM_DIR=$purismDir"
                    cmakeArgs += "-DPROSCENIA_PURISM_BUILD_DIR=$purismBuildDir"
                }
                arguments += cmakeArgs
            }
        }
    }

    buildTypes {
        debug {
            externalNativeBuild {
                cmake {
                    // Avoid NDK's default -O0 in Debug builds so Live2D and asset decoding stay responsive.
                    arguments += listOf(
                        "-DCMAKE_CXX_FLAGS_DEBUG=-O2 -g",
                        "-DCMAKE_C_FLAGS_DEBUG=-O2 -g",
                    )
                }
            }
        }
    }

    externalNativeBuild {
        cmake {
            // Directly builds the mainline Proscenia target with zero source duplication.
            path = file("../../CMakeLists.txt")
            version = "3.22.1"
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_11
        targetCompatibility = JavaVersion.VERSION_11
    }

    val bclDirProp = project.findProperty("prosceniaBclDir") as String?
    if (!bclDirProp.isNullOrBlank() && file(bclDirProp).isDirectory) {
        // Optional build-time staging of external Mono BCL (never committed to git).
        sourceSets.getByName("main").assets.directories.add(
            layout.buildDirectory.dir("generated/bclAssets").get().asFile.absolutePath
        )
    }
    val vorbisHeadersDirProp = project.findProperty("prosceniaVorbisHeadersDir") as String?
    if (!vorbisHeadersDirProp.isNullOrBlank() && file(vorbisHeadersDirProp).isDirectory) {
        // Optional build-time staging of external Vorbis setup headers (never committed to git).
        sourceSets.getByName("main").assets.directories.add(
            layout.buildDirectory.dir("generated/vorbisHeaderAssets").get().asFile.absolutePath
        )
    }
}

val bclDirProp = project.findProperty("prosceniaBclDir") as String?
if (!bclDirProp.isNullOrBlank() && file(bclDirProp).isDirectory) {
    val bclSrc = file(bclDirProp)
    val bclDest = layout.buildDirectory.dir("generated/bclAssets/bcl/mono-4.5")
    val syncBundledBcl = tasks.register<Sync>("syncBundledBcl") {
        from(bclSrc) {
            include("*.dll")
            include("Facades/*.dll")
            exclude("Microsoft.CodeAnalysis*.dll")
            exclude("Microsoft.Build*.dll")
        }
        into(bclDest)
        doLast {
            val destDir = bclDest.get().asFile
            val dlls = destDir.walkTopDown()
                .filter { it.isFile && it.name.endsWith(".dll") }
                .sortedBy { it.relativeTo(destDir).invariantSeparatorsPath }
                .toList()
            val totalBytes = dlls.sumOf { it.length() }
            bclDest.get().file("bcl_stamp.txt").asFile.writeText("${dlls.size}:$totalBytes\n")
        }
    }
    tasks.matching { it.name == "preBuild" }.configureEach {
        dependsOn(syncBundledBcl)
    }
}

val vorbisHeadersDirProp = project.findProperty("prosceniaVorbisHeadersDir") as String?
if (!vorbisHeadersDirProp.isNullOrBlank() && file(vorbisHeadersDirProp).isDirectory) {
    val vhSrc = file(vorbisHeadersDirProp)
    val vhDest = layout.buildDirectory.dir("generated/vorbisHeaderAssets/vorbis_headers")
    val syncBundledVorbisHeaders = tasks.register<Sync>("syncBundledVorbisHeaders") {
        from(vhSrc) {
            include("*.bin")
        }
        into(vhDest)
        doLast {
            val destDir = vhDest.get().asFile
            val bins = destDir.walkTopDown()
                .filter { it.isFile && it.name.endsWith(".bin") }
                .sortedBy { it.name }
                .toList()
            val totalBytes = bins.sumOf { it.length() }
            vhDest.get().file("vorbis_stamp.txt").asFile.writeText("${bins.size}:$totalBytes\n")
        }
    }
    tasks.matching { it.name == "preBuild" }.configureEach {
        dependsOn(syncBundledVorbisHeaders)
    }
}
