# Pre-script for the default env `none`: plain `pio run` stops here and asks
# for an env by name.
Import("env")  # noqa: F821

print("\nNo env named. Build one with:  pio run -e <env>")
print("The envs are listed in docs/system/firmware-build.md.\n")
env.Exit(1)  # noqa: F821
