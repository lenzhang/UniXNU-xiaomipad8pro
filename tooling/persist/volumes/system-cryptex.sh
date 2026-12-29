# SPDX-License-Identifier: BSD-2-Clause-Patent
# Runs in a volume of the system disk's main container, mounted read-write as the working directory (apfs_vm.volume_job), with
# the OS and App cryptexes mounted at /in/os and /in/app.
os_cryptex() {
    # The native arm64e installation does not use the x86 or Rosetta caches.
    /usr/bin/tar -C /in/os --exclude='./System/Library/dyld/dyld_shared_cache_x86_64*' \
        --exclude='./System/Library/dyld/aot_shared_cache*' -cpf - . | /usr/bin/tar -C "$1" -xpf -
    ls -lh "$1/System/Library/dyld/"
}
mkdir -p Cryptexes/App Cryptexes/OS
/usr/bin/tar -C /in/app -cpf - . | /usr/bin/tar -C Cryptexes/App -xpf -
os_cryptex Cryptexes/OS
du -sh .
