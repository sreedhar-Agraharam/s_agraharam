# IBM Storage Scale (GPFS) 6.0.2 — Single-Node Setup Guide on RHEL 10.2

**Environment:** IBM OneCloud VM  
**OS:** Red Hat Enterprise Linux 10.2 (Coughlan) — x86_64  
**Kernel:** 6.12.0-211.60.1.el10_2.x86_64  
**VM Hostname:** fslocation  
**VM IP:** 9.11.206.246  
**FQDN:** neerali-onecloud-admin.onecloud.stglabs.ibm.com  
**Date:** October 7–12, 2026  

---

## Table of Contents

1. [Overview](#1-overview)
2. [Prerequisites](#2-prerequisites)
3. [Phase 1 — Fix SSH for Root Login](#3-phase-1--fix-ssh-for-root-login)
4. [Phase 2 — Install OS Dependencies](#4-phase-2--install-os-dependencies)
5. [Phase 3 — Disable Secure Boot](#5-phase-3--disable-secure-boot)
6. [Phase 4 — Obtain and Run the Storage Scale Installer](#6-phase-4--obtain-and-run-the-storage-scale-installer)
7. [Phase 5 — Configure the Single-Node Cluster](#7-phase-5--configure-the-single-node-cluster)
8. [Phase 6 — Build GPL Module, Install & Deploy](#8-phase-6--build-gpl-module-install--deploy)
9. [Phase 7 — Verify GPFS is Working](#9-phase-7--verify-gpfs-is-working)
10. [Issues Encountered & Solutions](#10-issues-encountered--solutions)
11. [Appendix — Next Steps (NFS-Ganesha with GPFS FSAL)](#11-appendix--next-steps-nfs-ganesha-with-gpfs-fsal)

---

## 1. Overview

This document covers the complete installation of **IBM Storage Scale (formerly GPFS) 6.0.2** on a **single-node** RHEL 10.2 VM hosted on IBM OneCloud. The setup includes:

- A single GPFS cluster (`fslocation_cluster`)
- One filesystem (`scale_volume`) mounted at `/ibm/scale_volume`
- An 8 GB file-backed NSD (Network Shared Disk)
- NFS and SMB protocol support enabled via CES (Cluster Export Services)
- CES floating IP: `9.11.206.249`

### What is GPFS?

**GPFS (General Parallel File System)**, now branded as **IBM Storage Scale**, is a high-performance clustered parallel file system. It allows multiple machines to read/write the same files simultaneously with extreme speed and reliability. Unlike a normal local filesystem (ext4, xfs), GPFS can stripe data across many disks/nodes and provides cluster-wide locking, replication, and NFSv4 ACL support.

---

## 2. Prerequisites

| Requirement | Details |
|---|---|
| **OS** | RHEL 10.x (or CentOS/Fedora equivalent with `ID_LIKE="centos fedora"`) |
| **Root access** | Required for all steps |
| **Network interface** | `enp1s0` (verify with `ip -o -4 addr show`) |
| **Storage Scale installer** | Version 6.0.2 (obtained from internal NFS share or IBM Fix Central) |
| **SSH to self** | Root must be able to SSH to its own IP via public key |
| **Secure Boot** | Must be **disabled** (GPFS kernel module build fails with Secure Boot on) |

---

## 3. Phase 1 — Fix SSH for Root Login

GPFS requires the node to SSH to itself (and other nodes in multi-node setups) as root. IBM OneCloud VMs have a security hardening policy that blocks root SSH login.

### 3.1 — Generate SSH key (if not already present)

```bash
ls ~/.ssh/id_rsa.pub || ssh-keygen -b 2048 -t rsa -f ~/.ssh/id_rsa -q -N ""
```

### 3.2 — Add public key to authorized_keys

```bash
cat ~/.ssh/id_rsa.pub >> ~/.ssh/authorized_keys
chmod 700 ~/.ssh
chmod 600 ~/.ssh/authorized_keys
```

### 3.3 — Enable root login via SSH key

> **Issue:** The OneCloud hardening config (`00-complianceascode-hardening.conf`) sets `PermitRootLogin no`, which blocks all root SSH login — even with valid keys.

```bash
sed -i 's/^PermitRootLogin no/PermitRootLogin prohibit-password/' \
  /etc/ssh/sshd_config.d/00-complianceascode-hardening.conf
systemctl restart sshd
```

`prohibit-password` allows root login with SSH keys but not passwords.

### 3.4 — Verify SSH to self works

```bash
ssh -o StrictHostKeyChecking=no root@9.11.206.246 hostname
# Expected output: fslocation
```

---

## 4. Phase 2 — Install OS Dependencies

### 4.1 — Install build tools and runtime packages

```bash
dnf -y install kernel-devel-$(uname -r) kernel-headers-$(uname -r) \
  cpp gcc gcc-c++ binutils numactl java-21-openjdk-headless make \
  elfutils elfutils-devel rpcbind sssd-tools openldap-clients \
  bind-utils net-tools krb5-workstation python3 python3-pip unzip --skip-broken
```

**Package purposes:**

| Package | Why |
|---|---|
| `kernel-devel`, `kernel-headers` | Compile GPFS kernel module (must match running kernel) |
| `gcc`, `gcc-c++`, `cpp`, `make`, `binutils` | Compiler toolchain for GPL module build |
| `java-21-openjdk-headless` | GPFS GUI and tools need Java runtime |
| `rpcbind` | Required for NFS protocol |
| `python3`, `python3-pip` | GPFS ansible toolkit dependency |

### 4.2 — Fix /etc/hosts

Add an entry mapping the VM's IP to its FQDN (used by GPFS internally):

```bash
echo "9.11.206.246 neerali-onecloud-admin.onecloud.stglabs.ibm.com fslocation" >> /etc/hosts
```

### 4.3 — Note on CentOS/Gluster/Ceph packages

> **Not needed for GPFS.** The original CI script installed `centos-release-gluster`, `centos-release-ceph`, and `libgfapi-devel` — these are for the Gluster and Ceph FSAL backends in NFS-Ganesha. Since we are using the **GPFS FSAL**, these packages are not required and are unavailable on RHEL 10 anyway.

---

## 5. Phase 3 — Disable Secure Boot

> **Issue:** The GPFS kernel module build (`mmbuildgpl`) fails with:
> ```
> mmbuildgpl: Command is not supported in the secure boot enabled environment.
> ```
> GPFS compiles a GPL kernel module at install time, and Secure Boot prevents loading unsigned kernel modules.

### 5.1 — Check Secure Boot status

```bash
mokutil --sb-state
# Output: SecureBoot enabled
```

### 5.2 — Why `mokutil --disable-validation` didn't work

The `mokutil` approach requires interactive access to the **MOK Manager** screen during reboot. Since the OneCloud VM has **no GUI/VNC/console access**, this method is not possible.

Other approaches attempted:
- **`keyctl padd` to machine keyring** — returned `Permission denied` (kernel restriction)
- **Signing the module manually** — still requires MOK key enrollment during boot

### 5.3 — Solution: Request infra team to disable Secure Boot

A ticket was raised to the OneCloud infrastructure team requesting:
- Disable **Secure Boot** at the hypervisor level for VM `fslocation` (9.11.206.246)
- Reboot the VM after the change

**Ticket template used:**

> **Subject:** Disable Secure Boot on VM `fslocation` (9.11.206.246)  
> **Reason:** IBM Storage Scale (GPFS) 6.0.2 installation requires compiling a GPL kernel module (`mmbuildgpl`), which fails when Secure Boot is enabled. The VM has no console/VNC access for MOK Manager interaction.  
> **Action needed:** Disable Secure Boot in the VM's UEFI settings at the hypervisor level and reboot.

### 5.4 — Verify after infra team action

```bash
mokutil --sb-state
# Expected output: SecureBoot disabled
```

---

## 6. Phase 4 — Obtain and Run the Storage Scale Installer

### 6.1 — Mount the internal NFS share

The installer was obtained from an internal IBM NFS share (provided by Arunkumar Ravindranath):

```bash
mkdir -p /mnt/gpfs_related
mount -t nfs it2n01.pok.stglabs.ibm.com:/gpfs/fs1 /mnt/gpfs_related
```

### 6.2 — Copy the installer

```bash
INSTALLER_PATH="/mnt/gpfs_related/u/images/SPECTRUM_SCALE/6.0.2/Spectrum_Scale_Product/GA_Distribution/SE_Packages/Daily/latest/x86_64"
cp ${INSTALLER_PATH}/Storage_Scale_Developer-6.0.2.0-x86_64-Linux-install \
  /home/onecloud-user/GPFS/DOWNLOAD_STORAGE_SCALE/
```

### 6.3 — Run the installer

```bash
cd /home/onecloud-user/GPFS/DOWNLOAD_STORAGE_SCALE/
chmod +x Storage_Scale_Developer-6.0.2.0-x86_64-Linux-install
./Storage_Scale_Developer-6.0.2.0-x86_64-Linux-install --silent
```

This installs Storage Scale packages into `/usr/lpp/mmfs/` and registers GPFS services.

### 6.4 — Add spectrumscale to PATH

```bash
export PATH="$PATH:$(readlink -f /usr/lpp/mmfs/*/ansible-toolkit/)"
```

---

## 7. Phase 5 — Configure the Single-Node Cluster

### 7.1 — Initialize the cluster framework

```bash
spectrumscale setup -s 9.11.206.246 --storesecret
```

### 7.2 — Add node roles (all on the same host)

```bash
spectrumscale node add 9.11.206.246 -n    # NSD server role
spectrumscale node add 9.11.206.246 -p    # Protocol node role
spectrumscale node add -a 9.11.206.246    # Admin node role
```

### 7.3 — Configure CES and cluster name

```bash
spectrumscale config protocols -e 9.11.206.249    # CES floating IP
spectrumscale config gpfs -c fslocation_cluster    # Cluster name
```

> **How the CES IP was found:** The script pings IPs sequentially after the node's own IP (9.11.206.246) until it finds one that doesn't respond. `9.11.206.249` was the first unused IP in the subnet.

### 7.4 — Create the virtual NSD disk

```bash
dd if=/dev/zero of=/home/nsd1_disk bs=1M count=8192
```

This creates an 8 GB file filled with zeros that acts as the GPFS disk. In production, use a real block device.

### 7.5 — Register the NSD and configure filesystem

```bash
spectrumscale nsd add -p 9.11.206.246 -u dataAndMetadata \
  -fs scale_volume -fg 1 /home/nsd1_disk

spectrumscale config protocols -f scale_volume -m /ibm/scale_volume
```

### 7.6 — Enable protocols and disable unnecessary features

```bash
spectrumscale enable nfs
spectrumscale enable smb
spectrumscale callhome disable
spectrumscale config perfmon -r off
```

### 7.7 — Verify configuration

```bash
spectrumscale node list
spectrumscale nsd list
spectrumscale filesystem list
```

---

## 8. Phase 6 — Build GPL Module, Install & Deploy

### 8.1 — Build the GPFS kernel module

```bash
/usr/lpp/mmfs/bin/mmbuildgpl
```

Expected output:
```
mmbuildgpl: Building GPL module completed successfully
```

> This step **requires Secure Boot to be disabled** (see Phase 3).

### 8.2 — Install (pushes packages to all nodes, creates cluster & filesystem)

```bash
spectrumscale install
```

This step:
- Installs GPFS RPMs (`gpfs.base`, `gpfs.gpl`, `gpfs.license.dev`, etc.)
- Compiles the GPL kernel module
- Creates the GPFS cluster (`fslocation_cluster`)
- Creates NSDs and the `scale_volume` filesystem
- Mounts the filesystem at `/ibm/scale_volume`

### 8.3 — Deploy (configures protocols and CES)

```bash
spectrumscale deploy --precheck
spectrumscale deploy
```

This step:
- Configures CES (Cluster Export Services)
- Assigns the floating CES IP (`9.11.206.249`)
- Enables and starts NFS and SMB services
- Installs NFS-Ganesha (GPFS-bundled version: `gpfs.nfs-ganesha`, `gpfs.nfs-ganesha-gpfs`)

---

## 9. Phase 7 — Verify GPFS is Working

### 9.1 — Check GPFS daemon state

```bash
/usr/lpp/mmfs/bin/mmgetstate -a
```

```
 Node number  Node name               GPFS state  
--------------------------------------------------
           1  neerali-onecloud-admin  active
```

### 9.2 — Check cluster details

```bash
/usr/lpp/mmfs/bin/mmlscluster
```

```
GPFS cluster name:         fslocation_cluster.onecloud.stglabs.ibm.com
GPFS cluster id:           15103754451003676231
Repository type:           CCR
Node 1: neerali-onecloud-admin (quorum-manager)
```

### 9.3 — Check filesystem is mounted as GPFS

```bash
mount | grep gpfs
# scale_volume on /ibm/scale_volume type gpfs (rw,relatime,seclabel)

df -hT /ibm/scale_volume
# Filesystem     Type  Size  Used Avail Use% Mounted on
# scale_volume   gpfs  8.0G  1.4G  6.7G  17% /ibm/scale_volume
```

### 9.4 — Test read/write

```bash
echo "GPFS is working!" > /ibm/scale_volume/test_file.txt
cat /ibm/scale_volume/test_file.txt
# Output: GPFS is working!
rm /ibm/scale_volume/test_file.txt
```

### 9.5 — Check NFS and SMB services

```bash
/usr/lpp/mmfs/bin/mmces service list -a
```

---

## 10. Issues Encountered & Solutions

### Issue 1: `spectrumscale: command not found`

**Symptom:**
```
installer2.sh: line 48: spectrumscale: command not found
```

**Root Cause:** The Storage Scale installer zip filename was a placeholder (`Storage_Scale_5.2.x_x86_64.zip`). The `unzip` command failed silently, so the installer never ran and `/usr/lpp/mmfs/` was never created.

**Solution:** Obtained the actual installer binary from the internal NFS share (`it2n01.pok.stglabs.ibm.com:/gpfs/fs1`) and ran it directly:
```bash
./Storage_Scale_Developer-6.0.2.0-x86_64-Linux-install --silent
```

---

### Issue 2: SSH `Permission denied (publickey)`

**Symptom:**
```
root@9.11.206.246: Permission denied (publickey,gssapi-keyex,gssapi-with-mic)
```

**Root Cause:** The OneCloud compliance hardening config (`/etc/ssh/sshd_config.d/00-complianceascode-hardening.conf`) set `PermitRootLogin no`. Even though the SSH key was valid and accepted by the server (confirmed via `ssh -vvv`), the server rejected the login because root login was completely disabled.

**Key debug evidence:**
```
debug1: Server accepts key: /root/.ssh/id_rsa RSA SHA256:UzMDeq...
debug3: receive packet: type 51    ← authentication failure AFTER key accepted
```

**Solution:**
```bash
sed -i 's/^PermitRootLogin no/PermitRootLogin prohibit-password/' \
  /etc/ssh/sshd_config.d/00-complianceascode-hardening.conf
systemctl restart sshd
```

**Why not use `99-gpfs-local.conf`?** In OpenSSH, **the first matching directive wins**. Since `00-complianceascode-hardening.conf` is loaded before `99-gpfs-local.conf` (alphabetical order), the `PermitRootLogin no` from `00-` always took priority. The fix had to be applied directly to the `00-` file.

---

### Issue 3: `Could not connect to neerali-onecloud-admin.onecloud.stglabs.ibm.com via ssh`

**Symptom:**
```
[ FATAL ] Could not connect to neerali-onecloud-admin.onecloud.stglabs.ibm.com via ssh.
```

**Root Cause:** `hostname -i` resolved to a DNS name that SSH couldn't connect to (the SSH issue from Issue 2). Also, `/etc/hosts` didn't map the FQDN to the correct IP.

**Solution:** Fixed SSH (Issue 2) and added the correct mapping to `/etc/hosts`:
```bash
echo "9.11.206.246 neerali-onecloud-admin.onecloud.stglabs.ibm.com fslocation" >> /etc/hosts
```

---

### Issue 4: `mmbuildgpl` — Secure Boot blocks kernel module build

**Symptom:**
```
mmbuildgpl: Command is not supported in the secure boot enabled environment.
mmbuildgpl: Command failed.
```

**Root Cause:** GPFS compiles a GPL kernel module (`mmfslinux.ko`) at install time. With Secure Boot enabled, the kernel enforces module signature verification, and `mmbuildgpl` refuses to compile an unsigned module.

**Attempted workarounds that failed:**
1. `mokutil --disable-validation` — requires interactive MOK Manager during reboot; no console access on headless VM
2. `keyctl padd asymmetric "GPFS" %:.machine < key.der` — returned `Permission denied` (kernel lockdown)
3. Manual module signing — still requires MOK key enrollment during boot

**Solution:** Raised a ticket to the OneCloud infrastructure team to **disable Secure Boot at the hypervisor level**. After the infra team made the change and rebooted the VM:
```bash
mokutil --sb-state
# SecureBoot disabled
```

Then `mmbuildgpl` completed successfully.

---

### Issue 5: CentOS-specific packages unavailable on RHEL 10

**Symptom:**
```
No match for argument: centos-release-gluster
No match for argument: centos-release-ceph
```

**Root Cause:** The original CI script was designed for CentOS. Packages like `centos-release-gluster`, `centos-release-ceph`, and `glusterfs-*` don't exist on RHEL 10.

**Solution:** These packages are **not needed for GPFS**. They are only required if building NFS-Ganesha with Gluster or Ceph FSAL backends. Since we use the GPFS FSAL, skip them entirely and use `-DUSE_FSAL_GLUSTER=OFF -DUSE_FSAL_CEPH=OFF` when building NFS-Ganesha from source.

---

### Issue 6: `NODE2` and `NODE3` not set

**Symptom:**
```
Both NODE2 and NODE3 must be set.
```

**Root Cause:** The original script was designed for a 3-node cluster. We only had one VM.

**Solution:** Removed the NODE2/NODE3 requirement and their `spectrumscale node add` commands. All three roles (NSD server, protocol node, admin node) were assigned to the single node.

---

## 11. Appendix — Next Steps (NFS-Ganesha with GPFS FSAL)

If you need to build NFS-Ganesha from source with the GPFS FSAL (e.g., for testing a custom Ganesha build), follow these steps. Note that the `spectrumscale deploy` step already installed the GPFS-bundled NFS-Ganesha (`gpfs.nfs-ganesha`, `gpfs.nfs-ganesha-gpfs`).

### A. Install build dependencies

```bash
subscription-manager repos --enable codeready-builder-for-rhel-10-$(arch)-rpms

dnf -y install git bison flex cmake gcc-c++ libacl-devel krb5-devel \
  dbus-devel rpm-build redhat-rpm-config gdb libblkid-devel libcap-devel \
  xfsprogs-devel libnsl2-devel libnfsidmap-devel libwbclient-devel \
  userspace-rcu-devel selinux-policy-devel sqlite rpcbind --skip-broken
```

### B. Clone and build NFS-Ganesha

```bash
cd /home/onecloud-user/GPFS/
git init nfs-ganesha
cd nfs-ganesha
git fetch --depth=1 https://github.com/nfs-ganesha/nfs-ganesha refs/heads/next
git checkout -b refs/heads/next FETCH_HEAD
git submodule update --recursive --init || git submodule sync

mkdir build && cd build
/usr/lpp/mmfs/bin/mmces service disable nfs --force

cmake -DCMAKE_BUILD_TYPE=Maintainer \
  -DUSE_FSAL_GPFS=ON \
  -DUSE_FSAL_GLUSTER=OFF \
  -DUSE_FSAL_CEPH=OFF \
  -DUSE_FSAL_RGW=OFF \
  -DUSE_DBUS=ON \
  -D_MSPAC_SUPPORT=OFF \
  -DMONITORING=ON \
  -DUSE_MONITORING=ON \
  ../src

make dist
rpmbuild -ta --define "_srcrpmdir $PWD" --define "_rpmdir $PWD" *.tar.gz

rpm -e gpfs.nfs-ganesha gpfs.nfs-ganesha-gpfs --nodeps 2>/dev/null || true
dnf -y install {x86_64,noarch}/*.rpm
```

### C. Export the GPFS volume via NFS

```bash
/usr/lpp/mmfs/bin/mmces service enable nfs
echo "NFSv4 { Graceless = true; Enforce_utf8_validation = True; }" >> /etc/ganesha/ganesha.conf
/usr/lpp/mmfs/bin/mmuserauth service create --data-access-method file --type userdefined
/usr/lpp/mmfs/bin/mmnfs export add /ibm/scale_volume -c "*(Access_Type=RW,Squash=none)"
/usr/lpp/mmfs/bin/mmchfs /ibm/scale_volume -k nfs4
/usr/lpp/mmfs/bin/mmnfs config change MINOR_VERSIONS=0,1,2
/usr/lpp/mmfs/bin/mmnfs config change ENFORCE_UTF8_VALIDATION=true
systemctl daemon-reload
systemctl start nfs-ganesha
systemctl status nfs-ganesha
```

---

## Final State Summary

| Component | Status |
|---|---|
| **GPFS Daemon** | Active |
| **Cluster** | `fslocation_cluster` (1 node, quorum-manager) |
| **Filesystem** | `scale_volume` — 8 GB, mounted at `/ibm/scale_volume`, type `gpfs` |
| **NSD** | `nsd1` — file-backed at `/home/nsd1_disk` |
| **NFS** | Active (via CES) |
| **SMB** | Active (via CES) |
| **CES IP** | `9.11.206.249` |
| **Secure Boot** | Disabled |

---

*Document prepared: October 12, 2026*  
*Author: Sreedhar Agraharam (with AI assistance)*
