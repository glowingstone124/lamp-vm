import org.gradle.api.tasks.Exec
import java.io.File

plugins {
    kotlin("multiplatform")
}

val vmRoot = rootProject.projectDir.resolve("../..").canonicalFile
val nativeCoreBuildDir = rootProject.layout.buildDirectory
    .dir("native-core").get().asFile
val jniObject = layout.buildDirectory.file("jni/lampvm_jni.o").get().asFile
val javaHome = file(System.getProperty("java.home"))

data class AppleToolchain(
    val developerDir: File,
    val clang: String,
    val sdk: String,
)

fun commandOutput(command: List<String>, environment: Map<String, String> = emptyMap()): String? {
    val process = ProcessBuilder(command)
        .redirectErrorStream(true)
        .apply { this.environment().putAll(environment) }
        .start()
    val output = process.inputStream.bufferedReader().use { it.readText() }.trim()
    return if (process.waitFor() == 0) output else null
}

val appleToolchain: AppleToolchain? = if (
    System.getProperty("os.name").startsWith("Mac", ignoreCase = true)
) {
    val selectedDeveloperDir = commandOutput(listOf("/usr/bin/xcode-select", "-p"))
    val candidates = listOfNotNull(
        System.getenv("DEVELOPER_DIR"),
        "/Applications/Xcode.app/Contents/Developer",
        selectedDeveloperDir,
    ).distinct().map(::File)
    val developerDir = candidates.firstOrNull {
        it.resolve("Toolchains/XcodeDefault.xctoolchain/usr/bin/clang").isFile &&
            it.resolve("Platforms/MacOSX.platform/Developer/SDKs").isDirectory
    }
    developerDir?.let {
        val environment = mapOf("DEVELOPER_DIR" to it.absolutePath)
        val clang = commandOutput(
            listOf("/usr/bin/xcrun", "--sdk", "macosx", "--find", "clang"),
            environment,
        )
        val sdk = commandOutput(
            listOf("/usr/bin/xcrun", "--sdk", "macosx", "--show-sdk-path"),
            environment,
        )
        if (clang != null && sdk != null) AppleToolchain(it, clang, sdk) else null
    }
} else {
    null
}

val nativeCoreConfigureArgs = mutableListOf(
    "cmake",
    "-S", rootProject.file("native-core").absolutePath,
    "-B", nativeCoreBuildDir.absolutePath,
    "-DCMAKE_BUILD_TYPE=Debug",
    "-DLAMPVM_ROOT=${vmRoot.absolutePath}",
)
appleToolchain?.let {
    nativeCoreConfigureArgs += "-DCMAKE_C_COMPILER=${it.clang}"
    nativeCoreConfigureArgs += "-DCMAKE_OSX_SYSROOT=${it.sdk}"
}

val configureNativeCore by tasks.registering(Exec::class) {
    inputs.file(rootProject.file("native-core/CMakeLists.txt"))
    inputs.file(vmRoot.resolve("include/lampvm/debug_api.h"))
    appleToolchain?.let {
        inputs.property("xcodeDeveloperDir", it.developerDir.absolutePath)
        inputs.property("macosSdk", it.sdk)
    }
    outputs.file(nativeCoreBuildDir.resolve("CMakeCache.txt"))
    doFirst {
        val cache = nativeCoreBuildDir.resolve("CMakeCache.txt")
        appleToolchain?.let { toolchain ->
            if (cache.isFile) {
                val contents = cache.readText()
                val compilerMatches = contents.lineSequence().any {
                    it.startsWith("CMAKE_C_COMPILER:") &&
                        it.substringAfter('=') == toolchain.clang
                }
                val sdkMatches = contents.lineSequence().any {
                    it.startsWith("CMAKE_OSX_SYSROOT:") &&
                        it.substringAfter('=') == toolchain.sdk
                }
                if (!compilerMatches || !sdkMatches) {
                    delete(cache, nativeCoreBuildDir.resolve("CMakeFiles"))
                }
            }
        }
    }
    appleToolchain?.let { environment("DEVELOPER_DIR", it.developerDir.absolutePath) }
    commandLine(nativeCoreConfigureArgs)
}

val buildNativeCore by tasks.registering(Exec::class) {
    dependsOn(configureNativeCore)
    inputs.dir(vmRoot.resolve("src"))
    outputs.file(nativeCoreBuildDir.resolve("liblampvm_core.dylib"))
    commandLine("cmake", "--build", nativeCoreBuildDir.absolutePath, "--parallel")
}

val compileJniShim by tasks.registering(Exec::class) {
    inputs.file(project.file("src/nativeMain/c/lampvm_jni.c"))
    outputs.file(jniObject)
    doFirst { jniObject.parentFile.mkdirs() }
    val compiler = appleToolchain?.clang ?: "cc"
    val compilerArgs = mutableListOf(
        compiler,
        "-std=c11",
        "-fPIC",
        "-I${javaHome.resolve("include").absolutePath}",
        "-I${javaHome.resolve("include/darwin").absolutePath}",
        "-c", project.file("src/nativeMain/c/lampvm_jni.c").absolutePath,
        "-o", jniObject.absolutePath,
    )
    appleToolchain?.let {
        compilerArgs.addAll(1, listOf("-isysroot", it.sdk))
        environment("DEVELOPER_DIR", it.developerDir.absolutePath)
    }
    commandLine(compilerArgs)
}

kotlin {
    macosArm64("native") {
        compilations.getByName("main") {
            cinterops.create("lampvm") {
                definitionFile.set(project.file("src/nativeInterop/cinterop/lampvm.def"))
                includeDirs(vmRoot.resolve("include"))
                compilerOpts("-I${vmRoot.resolve("include").absolutePath}")
            }
        }
        binaries.sharedLib {
            baseName = "lampvm_debug_bridge"
            linkerOpts(
                jniObject.absolutePath,
                "-L${nativeCoreBuildDir.absolutePath}",
                "-llampvm_core",
                "-Wl,-rpath,@loader_path",
            )
        }
    }
}

tasks.matching {
    it.name.startsWith("link") && it.name.endsWith("SharedNative")
}.configureEach {
    dependsOn(buildNativeCore, compileJniShim)
}
