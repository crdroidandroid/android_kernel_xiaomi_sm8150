// SPDX-License-Identifier: GPL-2.0

// Copyright (C) 2026 Google LLC.

use core::{mem::MaybeUninit, ptr::NonNull};

use crate::{
    content::{ContentListeners, DmaBufContent, Listener},
    poll::FileMonitor,
    THIS_MODULE,
};

use kernel::{
    alloc::{AllocError, Flags},
    anon_inodes::{
        anon_inode_create_getfile, anon_inode_getfile, AnonInodeFileInterface, AnonInodeFileVTable,
    },
    bindings, device,
    dma_buf::DmaBuf,
    error::to_result,
    ffi,
    fs::{file::mode, file::Offset, File, LocalFile},
    mm::{virt::VmaNew, Mm},
    new_mutex,
    prelude::*,
    seq_file::SeqFile,
    seq_print,
    sync::{Arc, Mutex},
    task::Pid,
    types::{ARef, AlwaysRefCounted, ForeignOwnable},
    uaccess::UserSlice,
    uapi, warn_on,
};

pub(crate) static WRAP_FOPS: AnonInodeFileVTable<Wrap> = AnonInodeFileVTable::new(&THIS_MODULE);

pub(crate) fn create_wrap_file(
    name: &CStr,
    ptr: <Wrap as AnonInodeFileInterface>::Ptr,
    flags: u32,
) -> Result<ARef<File>, (Error, <Wrap as AnonInodeFileInterface>::Ptr)> {
    if ptr.make_inode {
        anon_inode_create_getfile::<Wrap>(name, ptr, flags, &WRAP_FOPS)
    } else {
        anon_inode_getfile::<Wrap>(name, ptr, flags, &WRAP_FOPS)
    }
}

enum WrapOwner {
    Process { mm: ARef<Mm>, pid: Pid },
    Device(ARef<device::Device>),
    None,
}

enum Caller {
    CurrentTask,
    Device(ARef<device::Device>),
}

enum VmaFile {
    /// This is the case where the `vma_file` matches the file our driver is bound to, in this
    /// case we can be sure that the raw pointer stays valid as long as our driver is. We don't
    /// want to acquire an additional reference on the `file` as that would create a circular
    /// reference on file and prevent it from ever being freed.
    /// Since `VmaFile` and its containing structure `WrapInfo` are decoupled from the driver's
    /// lifetime via `Arc` - this enum could survive the driver - we make sure to reset the
    /// enum value when the `Wrap` is dropped. Doing this does not impact operation because
    /// the enum is not actually accessed from outside the driver (i.e. as part of the task_work
    /// code that holds the other reference to the `Arc`.)
    Internal(*const bindings::file),

    /// We are mapping a file different from the file our driver is bound to (the common case).
    External(ARef<File>),

    /// No file is mapped.
    None,
}

// SAFETY: It is safe to send the enum `VmaFile` across thread boundaries.
unsafe impl Send for VmaFile {}

enum WrapState {
    InUse(usize),
    Available,
}

struct MonitorEntry {
    filemon: Arc<FileMonitor>,
    slot: usize,
    seq_num: i64,
}

pub(crate) struct WrapInfo {
    pub(crate) content: Option<DmaBufContent>,
    owner: WrapOwner,
    allow_guests: bool,
    vma_file: VmaFile,
    num_pending_mmaps: usize,
    state: WrapState,
    num_mappable_refs: usize,
    monitors: KVec<MonitorEntry>,
    pub(crate) close_on_exec: bool,
}

impl Drop for WrapInfo {
    fn drop(&mut self) {
        for MonitorEntry {
            filemon,
            seq_num,
            slot,
        } in core::mem::take(&mut self.monitors)
        {
            _ = filemon.free_slot(slot, seq_num);
        }
    }
}

impl WrapInfo {
    fn new(close_on_exec: bool) -> Self {
        Self {
            content: None,
            owner: WrapOwner::None,
            allow_guests: false,
            vma_file: VmaFile::None,
            num_pending_mmaps: 0,
            state: WrapState::Available,
            num_mappable_refs: 0,
            monitors: KVec::default(),
            close_on_exec,
        }
    }

    fn get_valid_owner(&mut self) -> Option<(&Mm, Pid)> {
        if let WrapOwner::Process { mm, .. } = &self.owner {
            if !mm.has_users() {
                self.reset_owner();
            }
        }

        match &self.owner {
            WrapOwner::Process { mm, pid } => Some((mm, *pid)),
            _ => None,
        }
    }

    fn has_owner(&mut self) -> bool {
        match &self.owner {
            WrapOwner::None => false,
            WrapOwner::Process { .. } => self.get_valid_owner().is_some(),
            WrapOwner::Device(_dev) => true,
        }
    }

    fn reset_owner(&mut self) {
        self.owner = WrapOwner::None;
        self.allow_guests = false;
        self.generate_event(uapi::WRAPFD_EVENT_UNOWN);
    }

    fn reset_vmafile_and_notify_unmapped(&mut self) {
        self.vma_file = VmaFile::None;
        self.generate_event(uapi::WRAPFD_EVENT_UNMAP);
    }

    fn owned_by_current_task(&mut self) -> bool {
        let Some((mm, _pid)) = self.get_valid_owner() else {
            return false;
        };
        current!().mm().map(|cmm| &**cmm) == Some(mm)
    }

    fn owned_by_device(&self, dev: &device::Device) -> bool {
        matches!(&self.owner, WrapOwner::Device(owning_dev) if *dev == **owning_dev)
    }

    fn owned_by(&mut self, caller: &Caller) -> bool {
        match caller {
            Caller::CurrentTask => self.owned_by_current_task(),
            Caller::Device(dev) => self.owned_by_device(dev),
        }
    }

    fn has_pending_mmaps(&self) -> bool {
        !matches!(self.vma_file, VmaFile::None) && self.num_pending_mmaps > 0
    }

    fn vma_count(&mut self) -> usize {
        let vma_file_ptr = match self.vma_file {
            VmaFile::None => return 0,
            VmaFile::Internal(file_ptr) => file_ptr,
            VmaFile::External(ref file) => file.as_ptr().cast_const(),
        };

        // SAFETY: `vma_file_ptr` points to a live, opened `struct file`: either the wrap's own
        // file (cleared in `Wrap::release` before destruction) or an external file kept alive
        // via `ARef<File>` in `VmaFile::External`.
        let mapping = unsafe { (*vma_file_ptr).f_mapping };

        // SAFETY: `mapping` came from an opened `struct file`'s `f_mapping`, which is guaranteed
        // non-null and remains valid while `self.vma_file` is intact.
        unsafe { bindings::i_mmap_lock_read(mapping) };

        // SAFETY: `mapping` is valid, and `i_mmap.rb_root` is protected by `i_mmap_lock_read`
        // held above.
        let mut node = unsafe { bindings::rb_first(&raw const (*mapping).i_mmap.rb_root) };
        let mut count = 0;

        while !node.is_null() {
            count += 1;
            // SAFETY: `node` is non-null and belongs to the `rb_root` protected by the read
            // lock held above.
            node = unsafe { bindings::rb_next(node) };
        }

        // SAFETY: `mapping` is valid and matches the read lock acquired above.
        unsafe { bindings::i_mmap_unlock_read(mapping) };

        if count == 0 && self.num_pending_mmaps == 0 {
            self.reset_vmafile_and_notify_unmapped();
        }

        count
    }

    fn map_count(&mut self) -> usize {
        self.vma_count() + self.num_mappable_refs
    }

    fn is_mapped_or_notify_unmapped(&mut self) -> bool {
        self.has_pending_mmaps() || self.map_count() > 0
    }

    fn check_accessible(&mut self) -> Result<&DmaBufContent> {
        if !(self.allow_guests || !self.has_owner() || self.owned_by_current_task()) {
            return Err(EBUSY);
        }

        self.content.as_ref().ok_or(ENOENT)
    }

    fn check_modifiable(&mut self, caller: &Caller) -> Result<()> {
        if !self.owned_by(caller) {
            return Err(EBUSY);
        }

        if matches!(self.state, WrapState::InUse(_)) || self.is_mapped_or_notify_unmapped() {
            return Err(EINVAL);
        }

        Ok(())
    }

    fn check_modifiable_and_has_content(&mut self, caller: &Caller) -> Result<()> {
        self.check_modifiable(caller)?;

        if self.content.is_none() {
            return Err(ENOENT);
        }

        Ok(())
    }

    pub(crate) fn get_slot(&self, filemon: &FileMonitor) -> Option<(usize, i64)> {
        self.monitors.iter().find_map(
            |MonitorEntry {
                 filemon: existing_filemon,
                 slot,
                 seq_num,
             }| { (existing_filemon.as_ref() == filemon).then_some((*slot, *seq_num)) },
        )
    }

    pub(crate) fn attach_monitor(
        &mut self,
        filemon: Arc<FileMonitor>,
        slot: usize,
        seq_num: i64,
    ) -> Result<()> {
        if let Some(_entry) = self.monitors.iter().find(
            |MonitorEntry {
                 filemon: existing_filemon,
                 ..
             }| existing_filemon.as_ref() == filemon.as_ref(),
        ) {
            return Err(EEXIST);
        }

        self.monitors.push(
            MonitorEntry {
                filemon,
                slot,
                seq_num,
            },
            GFP_KERNEL,
        )?;

        Ok(())
    }

    pub(crate) fn detach_monitor(&mut self, filemon: &FileMonitor) -> Result<()> {
        let Some(index) = self
            .monitors
            .iter()
            .position(|entry| entry.filemon.as_ref() == filemon)
        else {
            return Err(EINVAL);
        };

        _ = self.monitors.remove(index);

        Ok(())
    }

    fn generate_event(&mut self, event: u32) {
        // If `generate_wrap_event` returns an error, it is because the slot no longer belongs to
        // this wrap, i.e. it has either been cleared or has already been reused as indicated by a
        // mismatched `seq_num`. In that case we no longer need to keep track of it in our list of
        // monitor entries.
        self.monitors.retain(|entry| {
            entry
                .filemon
                .generate_wrap_event(entry.slot, entry.seq_num, event)
                .is_ok()
        });
    }
}

enum AllowState {
    AllowGuests,
    ProhibitGuests,
}

#[pin_data]
pub(crate) struct Wrap {
    pub(crate) inner: Arc<Mutex<WrapInfo>>,

    // Set once on construction, never modified afterwards, does not need to be guarded by
    // the lock.
    pub(crate) make_inode: bool,
}

struct UseGuard<'a>(&'a Wrap);

impl<'a> Drop for UseGuard<'a> {
    fn drop(&mut self) {
        let mut guard = self.0.inner.lock();
        guard.state = match guard.state {
            WrapState::Available => {
                warn_on!(true);
                WrapState::Available
            }
            WrapState::InUse(1) => WrapState::Available,
            WrapState::InUse(n) => WrapState::InUse(n - 1),
        };
    }
}

impl Wrap {
    pub(crate) fn new(close_on_exec: bool, make_inode: bool) -> impl PinInit<Self, Error> {
        try_pin_init!(Self {
            inner: Arc::pin_init(new_mutex!(WrapInfo::new(close_on_exec)), GFP_KERNEL)?,
            make_inode,
        })
    }

    fn begin_use(&self, info: &mut WrapInfo) -> UseGuard<'_> {
        info.state = match info.state {
            WrapState::Available => WrapState::InUse(1),
            WrapState::InUse(n) => WrapState::InUse(n + 1),
        };
        UseGuard(self)
    }

    fn file_ioctl(&self, cmd: u32, arg: usize) -> Result<isize> {
        let (_use_guard, dmabuf) = {
            let mut guard = self.inner.lock();
            let content = guard.check_accessible()?;

            let dmabuf = content.dmabuf.clone();
            (self.begin_use(&mut guard), dmabuf)
        };

        DmaBufContent::ioctl(&dmabuf, cmd, arg)
    }

    fn get_wrap_state(&self, user_slice: UserSlice) -> Result<isize> {
        let (mut reader, mut writer) = user_slice.reader_writer();
        let mut get_state_args = reader.read::<uapi::wrapfd_get_state>()?;

        if get_state_args.reserved != 0 || get_state_args.pad != 0 {
            return Err(EINVAL);
        }

        get_state_args.state = {
            let guard = self.inner.lock();

            if let Some(ref content) = guard.content {
                if content.is_writable() {
                    uapi::WRAPFD_CONTENT_RDWR
                } else {
                    uapi::WRAPFD_CONTENT_RDONLY
                }
            } else {
                uapi::WRAPFD_CONTENT_EMPTY
            }
        };

        writer.write(&get_state_args)?;

        Ok(0)
    }

    fn acquire_ownership(&self) -> Result<isize> {
        let mut guard = self.inner.lock();

        if guard.owned_by_current_task() {
            return Ok(0);
        }

        if guard.has_owner() {
            return Err(EBUSY);
        }

        if guard.content.is_none() {
            return Err(ENOENT);
        }

        if matches!(guard.state, WrapState::InUse(_)) || guard.is_mapped_or_notify_unmapped() {
            return Err(EINVAL);
        }

        let current = current!();
        let mm: &Mm = current.mm().ok_or(EINVAL)?;
        guard.owner = WrapOwner::Process {
            mm: ARef::from(mm),
            pid: current.tgid(),
        };
        guard.generate_event(uapi::WRAPFD_EVENT_OWN);

        Ok(0)
    }

    fn release_ownership(&self) -> Result<isize> {
        let mut guard = self.inner.lock();

        if !guard.owned_by_current_task() {
            return Err(EBUSY);
        }

        guard.reset_owner();

        Ok(0)
    }

    fn load(&self, user_slice: UserSlice) -> Result<isize> {
        let mut reader = user_slice.reader();
        let load_args = reader.read::<uapi::wrapfd_load>()?;

        let file_offset: Offset = load_args.file_offs.try_into()?;
        let buf_offset: Offset = load_args.buf_offs.try_into()?;
        let len: Offset = load_args.len.try_into()?;

        if file_offset < 0 || buf_offset < 0 || len <= 0 {
            return Err(EINVAL);
        }

        if load_args.reserved != 0 || load_args.pad != 0 {
            return Err(EINVAL);
        }

        let localfile = LocalFile::fget(load_args.fd)?;

        let f_mode = localfile.mode();

        if (f_mode & mode::FMODE_READ) == 0 {
            return Err(EBADF);
        }

        // SAFETY: `f_op` is a valid pointer to `struct file_operations` for an open file.
        if unsafe { (*(*localfile.as_ptr()).f_op).read_iter }.is_none() {
            return Err(EINVAL);
        }

        if (f_mode & mode::FMODE_CAN_READ) == 0 {
            return Err(EINVAL);
        }

        if (f_mode & mode::FMODE_CAN_ODIRECT) == 0 {
            return Err(EINVAL);
        }

        let Some(end) = file_offset.checked_add(len) else {
            return Err(EINVAL);
        };

        if end > localfile.i_size_read() {
            return Err(EINVAL);
        }

        let (_use_guard, dmabuf) = {
            let mut guard = self.inner.lock();
            guard.generate_event(uapi::WRAPFD_EVENT_LOAD);

            let content = match guard.check_accessible() {
                Ok(content) => content,
                Err(err) => {
                    guard.generate_event(uapi::WRAPFD_EVENT_LOAD_DONE);
                    return Err(err);
                }
            };

            if !content.is_writable() {
                guard.generate_event(uapi::WRAPFD_EVENT_LOAD_DONE);
                return Err(EACCES);
            }

            let dmabuf = content.dmabuf.clone();
            (self.begin_use(&mut guard), dmabuf)
        };

        let result = DmaBufContent::load(&dmabuf, localfile, file_offset, buf_offset, len);
        self.inner
            .lock()
            .generate_event(uapi::WRAPFD_EVENT_LOAD_DONE);
        result
    }

    fn rewrap(&self, user_slice: UserSlice) -> Result<u32> {
        let mut reader = user_slice.reader();
        let rewrap_args = reader.read::<uapi::wrapfd_rewrap>()?;

        if (rewrap_args.prot & !(bindings::PROT_WRITE | bindings::PROT_READ)) != 0 {
            return Err(EINVAL);
        }

        if rewrap_args.reserved != 0 || rewrap_args.pad != 0 {
            return Err(EINVAL);
        }

        let (_use_guard, content, close_on_exec, was_writable) = {
            let mut guard = self.inner.lock();
            guard.check_modifiable(&Caller::CurrentTask)?;

            let Some(mut content) = guard.content.take() else {
                return Err(ENOENT);
            };

            let was_writable = content.is_writable();
            match content.make_writable((rewrap_args.prot & bindings::PROT_WRITE) != 0) {
                Ok(()) => {}
                Err(err) => {
                    guard.content = Some(content);
                    return Err(err);
                }
            }

            (
                self.begin_use(&mut guard),
                content,
                guard.close_on_exec,
                was_writable,
            )
        };

        let result = match KBox::pin_init(Wrap::new(close_on_exec, self.make_inode), GFP_KERNEL) {
            Ok(new_wrap) => DmaBufContent::publish_wrap(new_wrap, content, close_on_exec, true),
            Err(err) => Err((err, content)),
        };

        match result {
            Err((err, mut content)) => {
                // Restore original wrap.
                _ = content.make_writable(was_writable);
                self.inner.lock().content = Some(content);

                Err(err)
            }
            Ok(fd) => Ok(fd),
        }
    }

    fn empty(&self) -> Result<isize> {
        let _content = {
            let mut guard = self.inner.lock();
            guard.check_modifiable_and_has_content(&Caller::CurrentTask)?;
            guard.content.take()
        };
        Ok(0)
    }

    fn allow_guests(&self, caller: Caller, allow: AllowState) -> Result {
        let mut guard = self.inner.lock();

        match allow {
            AllowState::AllowGuests => {
                if !guard.owned_by(&caller) {
                    return Err(EBUSY);
                }

                if guard.content.is_none() {
                    return Err(ENOENT);
                }

                guard.allow_guests = true;
            }
            AllowState::ProhibitGuests => {
                guard.check_modifiable(&caller)?;
                guard.allow_guests = false;
            }
        }

        Ok(())
    }

    pub(crate) fn repopulate(&self, wrap_file: &LocalFile, fd: u32) -> Result<bool> {
        let f_mode = wrap_file.mode();

        let mut prot = 0;
        if (f_mode & mode::FMODE_READ) != 0 {
            prot |= bindings::PROT_READ;
        }
        if (f_mode & mode::FMODE_WRITE) != 0 {
            prot |= bindings::PROT_WRITE;
        }
        if prot == 0 {
            return Err(EINVAL);
        }

        let _use_guard = {
            let mut guard = self.inner.lock();

            if guard.has_owner() && !guard.owned_by_current_task() {
                return Err(EBUSY);
            }

            if matches!(guard.state, WrapState::InUse(_))
                || guard.is_mapped_or_notify_unmapped()
                || guard.content.is_some()
            {
                return Err(EINVAL);
            }

            self.begin_use(&mut guard)
        };

        let content = DmaBufContent::new(fd, prot)?;

        let size = content.dmabuf.size();
        let size = Offset::try_from(size)?;

        // SAFETY: `args.fd` is a valid file descriptor, otherwise `DmaBufContent::new` would have
        // failed.
        let close_on_exec = unsafe { bindings::get_close_on_exec(fd) };

        // i_size_write() cannot be called safely on the singleton anon inode, so only invoke it on
        // distinct anon inodes.
        if self.make_inode {
            // SAFETY: `wrap_file` is a valid `kernel::fs::LocalFile` reference, ensuring
            // `wrap_file.as_ptr()` is non-null and points to an active `struct file`.
            let inode = unsafe { bindings::file_inode(wrap_file.as_ptr()) };

            // SAFETY: `file_inode` on a valid `struct file` returns a non-null, valid pointer to
            // its `struct inode`.
            unsafe { bindings::i_size_write(inode, size) };
        }

        let mut guard = self.inner.lock();
        guard.content = Some(content);
        guard.close_on_exec = close_on_exec;

        Ok(close_on_exec)
    }
}

#[vtable]
impl AnonInodeFileInterface for Wrap {
    type Ptr = Pin<KBox<Self>>;

    fn release(wrap: Self::Ptr) {
        // The driver instance and the associated file are about to go away, let's make sure
        // we don't leave a dangling raw pointer to the file inside the VmaFile enum.
        wrap.inner.lock().vma_file = VmaFile::None;

        drop(wrap);
    }

    fn llseek(
        wrap: <Self::Ptr as ForeignOwnable>::Borrowed<'_>,
        offs: Offset,
        whence: ffi::c_int,
    ) -> Result<Offset> {
        let (_use_guard, dmabuf) = {
            let mut guard = wrap.inner.lock();
            let content = guard.check_accessible()?;

            let dmabuf = content.dmabuf.clone();
            (wrap.begin_use(&mut guard), dmabuf)
        };
        DmaBufContent::llseek(&dmabuf, offs, whence)
    }

    fn mmap(
        wrap: <Self::Ptr as ForeignOwnable>::Borrowed<'_>,
        file: &File,
        vma: &VmaNew,
    ) -> Result {
        let mut guard = wrap.inner.lock();
        let content = guard.check_accessible()?;

        let mut make_rdonly = false;

        if !content.is_writable() {
            if vma.writable() {
                return Err(EACCES);
            }

            make_rdonly = (vma.flags() & kernel::mm::virt::flags::MAYWRITE) != 0;
        }

        // SAFETY: is_cow_mapping() only tests a scalar value with bit operations using well-defined
        // constants, and is therefore safe.
        let is_cow_mapping = unsafe { bindings::is_cow_mapping(vma.flags()) };

        // COW-capable mappings can be used to extract the pfn of the different pages that can back
        // a buffer. In this context, COW-capable mappings do not make much sense, as a COW
        // allocated page, would not be part of the DMABUF's constituent pages anyway, so just
        // forbid those types of mappings.
        if is_cow_mapping {
            return Err(EINVAL);
        }

        // SAFETY: Reading the personality field of the current task is always safe.
        let personality = unsafe { (*current!().as_ptr()).personality };
        let read_implies_exec = (personality & bindings::READ_IMPLIES_EXEC) != 0;

        // wrapfds are not meant to be executable. PROT_EXEC can be set explicitly by the caller,
        // implicitly in do_mmap() if the process' personality contains the READ_IMPLIES_EXEC flag,
        // or both.
        //
        // On kernel versions 6.15+ SB_I_NOEXEC is set on the anonymous inode superblock via
        // commit 1ed95281c0c7 ("anon_inode: raise SB_I_NODEV and SB_I_NOEXEC"). So, the
        // READ_IMPLIES_EXEC flag does not set PROT_EXEC, and if the caller requests it, mmap()
        // fails with errno set to EPERM. This is only necessary for kernels that do not set
        // SB_I_NOEXEC on the anonymous inode superblock, so anything prior to 6.15.
        //
        // To emulate that as closely as possible, if the process' personality flags contains
        // READ_IMPLIES_EXEC, and prot contains PROT_READ, then assume it contains PROT_EXEC because
        // it was set implicitly--even if the caller set it themselves--and clear the corresponding
        // VM_EXEC flag, as well as VM_MAYEXEC to prevent upgrades via mprotect().
        //
        // Otherwise, the caller set PROT_EXEC explicitly, and that is rejected with errno set to
        // EPERM.
        //
        // The catch is that callers with the READ_IMPLIES_EXEC personality flag that explicitly
        // request PROT_EXEC will succeed, but their mappings will not be executable.
        if read_implies_exec && vma.readable() {
            // SAFETY: By the type invariants, `vma` is a valid struct undergoing initialization.
            // Since `vma` has not been used yet to create any mappings, clearing `VM_EXEC` at this
            // point is also safe.
            unsafe {
                bindings::vm_flags_clear(vma.as_ptr(), bindings::VM_EXEC as bindings::vm_flags_t)
            };
            // SAFETY: By the type invariants, `vma` is a valid struct undergoing initialization.
            unsafe { bindings::vma_set_page_prot(vma.as_ptr()) };
        }

        if vma.executable() {
            return Err(EPERM);
        }

        let dmabuf_ptr = content.dmabuf.as_ptr();

        // We're going to assume that this `mmap` call will succeed,  we'll increment the "pending"
        // counter now and `DeferredMmapCounter` will decrement it again upon return to user-space.
        DeferredMmapCounter::new(&wrap.inner, GFP_KERNEL)?.defer()?;
        guard.num_pending_mmaps += 1;

        // SAFETY: `dmabuf_ptr` and `vma` are valid pointers (`guard` keeps `content.dmabuf`
        // alive), and `vm_pgoff` is safely read from `vma`.
        to_result(unsafe {
            let pgoff = (*vma.as_ptr()).vm_pgoff;
            bindings::dma_buf_mmap(dmabuf_ptr, vma.as_ptr(), pgoff)
        })?;

        if make_rdonly {
            if vma.writable() {
                pr_warn!("wrapfd read-only content was mapped as writable\n");
                return Err(EACCES);
            }

            vma.try_clear_maywrite()?;
        }

        if vma.executable() {
            pr_warn!("wrapfd content cannot be mapped as executable\n");
            return Err(EPERM);
        }

        vma.try_clear_mayexec()?;

        /*
         * If remap_file_pages() succeeds on a VMA that maps a wrapped file, it will unconditionally
         * set VM_MAYWRITE by invoking do_mmap(), which will refer to the wrapped file's mmap()
         * f_op. This allows a read-only wrap to be made writable via mprotect() later.
         *
         * Setting VM_NO_REMAP_FILE_PAGES prevents remap_file_pages() from working on VMAs
         * associated with wrapped files.
         */
        vma.set_no_remap_file_pages();

        // We want clients to create these mappings explicitly, rather than implicitly via fork().
        vma.set_dontcopy();

        // SAFETY: `vma` is a valid reference to `struct vm_area_struct`.
        let vma_file_raw = unsafe { (*vma.as_ptr()).vm_file };

        // Either set the vma_file or double check that it has not changed if we're already mapped.
        match guard.vma_file {
            VmaFile::None => {
                if vma_file_raw == file.as_ptr() {
                    guard.vma_file = VmaFile::Internal(vma_file_raw);
                } else {
                    // SAFETY: In the `mmap` callback, `vm_file` points to a valid open
                    // `struct file` with an existing reference count. `File::from_raw_file` safely
                    // takes ownership of a reference to it.
                    let vma_file: ARef<File> = unsafe { File::from_raw_file(vma_file_raw) }.into();

                    guard.vma_file = VmaFile::External(vma_file);
                }
            }
            VmaFile::Internal(file_ptr) => {
                if file_ptr != vma_file_raw {
                    return Err(EINVAL);
                }
            }
            VmaFile::External(ref file) => {
                if file.as_ptr() != vma_file_raw {
                    return Err(EINVAL);
                }
            }
        }

        guard.generate_event(uapi::WRAPFD_EVENT_MAP);

        Ok(())
    }

    fn ioctl(
        wrap: <Self::Ptr as ForeignOwnable>::Borrowed<'_>,
        _file: &File,
        cmd: u32,
        arg: usize,
    ) -> Result<isize> {
        use kernel::ioctl::_IOC_SIZE;

        match cmd {
            uapi::WRAPFD_DEV_IOC_GET_STATE => {
                let user_slice = UserSlice::new(arg, _IOC_SIZE(cmd));
                wrap.get_wrap_state(user_slice)
            }
            uapi::WRAPFD_DEV_IOC_ACQUIRE_OWNERSHIP => wrap.acquire_ownership(),
            uapi::WRAPFD_DEV_IOC_RELEASE_OWNERSHIP => wrap.release_ownership(),
            uapi::WRAPFD_DEV_IOC_LOAD => {
                let user_slice = UserSlice::new(arg, _IOC_SIZE(cmd));
                wrap.load(user_slice)
            }
            uapi::WRAPFD_DEV_IOC_REWRAP => {
                let user_slice = UserSlice::new(arg, _IOC_SIZE(cmd));
                wrap.rewrap(user_slice).map(|fd| fd as isize)
            }
            uapi::WRAPFD_DEV_IOC_EMPTY => wrap.empty(),
            uapi::WRAPFD_DEV_IOC_ALLOW_GUESTS => wrap
                .allow_guests(Caller::CurrentTask, AllowState::AllowGuests)
                .map(|()| 0),
            uapi::WRAPFD_DEV_IOC_PROHIBIT_GUESTS => wrap
                .allow_guests(Caller::CurrentTask, AllowState::ProhibitGuests)
                .map(|()| 0),
            _ => wrap.file_ioctl(cmd, arg),
        }
    }

    #[cfg(CONFIG_COMPAT)]
    fn compat_ioctl(
        wrap: <Self::Ptr as ForeignOwnable>::Borrowed<'_>,
        file: &File,
        cmd: u32,
        mut arg: usize,
    ) -> Result<isize> {
        match cmd {
            uapi::WRAPFD_DEV_IOC_GET_STATE
            | uapi::WRAPFD_DEV_IOC_LOAD
            | uapi::WRAPFD_DEV_IOC_REWRAP => {
                // These commands are associated with pointers as arguments, so use compat_ptr()
                // on them.

                // SAFETY: `compat_ptr` is safe to call on 32bit user mode pointer.
                arg = unsafe { bindings::compat_ptr(arg as u32) } as usize;
            }

            _ => {}
        }

        Self::ioctl(wrap, file, cmd, arg)
    }

    #[cfg(CONFIG_PROC_FS)]
    fn show_fdinfo(wrap: <Self::Ptr as ForeignOwnable>::Borrowed<'_>, m: &SeqFile, _file: &File) {
        let mut guard = wrap.inner.lock();
        if matches!(&guard.owner, WrapOwner::Device(_dev)) {
            seq_print!(m, "owner:\t<device>\n");
        } else if let Some((_mm, pid)) = guard.get_valid_owner() {
            seq_print!(m, "owner:\t{}\n", pid);
        } else {
            seq_print!(m, "owner:\t<none>\n");
        }

        seq_print!(
            m,
            "guests:\t{}\n",
            if guard.allow_guests { "yes" } else { "no" }
        );
        seq_print!(m, "maps:\t{}\n", guard.map_count());

        if let Some(ref content) = guard.content {
            seq_print!(
                m,
                "rdonly:\t{}\n",
                if content.is_writable() { "no" } else { "yes" }
            );
            seq_print!(m, "type:\tdmabuf\n");

            seq_print!(m, "size:\t{}\n", content.dmabuf.size());

            // SAFETY: `content.dmabuf.file()` returns a valid `struct file`, so reading `f_count`
            // is safe.
            let file_count = unsafe { bindings::file_count(content.dmabuf.file().as_ptr()) };
            seq_print!(m, "count:\t{}\n", file_count - 1);

            seq_print!(m, "exp_name:\t{}\n", content.dmabuf.exporter_name());

            content.dmabuf.with_name(|opt_name| {
                if let Some(name) = opt_name {
                    seq_print!(m, "name:\t{name}\n");
                }
            });
        }
    }
}

/// Helper for keeping track of mmap operations: Will decrement the "num_pending_mmaps" counter
/// upon return to user space.
struct DeferredMmapCounter {
    inner: KBox<DeferredMmapCounterInner>,
}

#[repr(C)]
struct DeferredMmapCounterInner {
    twork: MaybeUninit<bindings::callback_head>,
    wrap_info: Arc<Mutex<WrapInfo>>,
}

impl DeferredMmapCounter {
    /// Create a new [`DeferredMmapCounter`].
    fn new(wrap_info: &Arc<Mutex<WrapInfo>>, flags: Flags) -> Result<Self, AllocError> {
        Ok(Self {
            inner: KBox::new(
                DeferredMmapCounterInner {
                    twork: MaybeUninit::uninit(),
                    wrap_info: Arc::clone(wrap_info),
                },
                flags,
            )?,
        })
    }

    /// Defer decrementing the counter until we return to user space.
    /// Fails if this is called from a context where we cannot run work when returning to userspace.
    /// (E.g., from a kthread.)
    fn defer(self) -> Result<()> {
        use bindings::task_work_notify_mode_TWA_RESUME as TWA_RESUME;

        // Task works are not available on kthreads.
        let current = kernel::current!();

        // Check if this is a kthread.
        // SAFETY: Reading `flags` from a task is always okay.
        if unsafe { ((*current.as_ptr()).flags & bindings::PF_KTHREAD) != 0 } {
            return Err(ENOTSUPP);
        }

        // Transfer ownership of the box's allocation to a raw pointer. This disables the
        // destructor, so we must manually convert it back to a KBox to drop it.
        //
        // Until we convert it back to a `KBox`, there are no aliasing requirements on this
        // pointer.
        let inner = KBox::into_raw(self.inner);

        // The `callback_head` field is first in the struct, so this cast correctly gives us a
        // pointer to the field.
        let callback_head = inner.cast::<bindings::callback_head>();

        let current = current.as_ptr();
        // SAFETY: This function currently has exclusive access to the `DeferredMmapCounterInner`,
        // so it is okay for us to perform unsynchronized writes to its `callback_head` field.
        unsafe { bindings::init_task_work(callback_head, Some(Self::do_defer)) };

        // SAFETY: This inserts the `DeferredMmapCounterInner` into the task workqueue for the
        // current task. If this operation is successful, then this transfers exclusive ownership of
        // the `callback_head` field to the C side until it calls `do_defer`, and we don't touch or
        // invalidate the field during that time.
        //
        // When the C side calls `do_defer`, the safety requirements of that method are
        // satisfied because when a task work is executed, the callback is given ownership of the
        // pointer.
        let res = unsafe { bindings::task_work_add(current, callback_head, TWA_RESUME) };

        if res != 0 {
            // SAFETY: Scheduling the task work failed, so we still have ownership of the box, so
            // we may destroy it.
            unsafe { drop(KBox::from_raw(inner)) };

            return Err(ENOTSUPP);
        }

        Ok(())
    }

    /// # Safety
    ///
    /// The provided pointer must point at the `twork` field of a `DeferredMmapCounterInner` stored
    /// in a `KBox`, and the caller must pass exclusive ownership of that `KBox`.
    unsafe extern "C" fn do_defer(inner: *mut bindings::callback_head) {
        // SAFETY: The caller just passed us ownership of this box.
        let inner = unsafe { KBox::from_raw(inner.cast::<DeferredMmapCounterInner>()) };
        inner.wrap_info.lock().num_pending_mmaps -= 1;

        // The allocation is freed when `inner` goes out of scope.
    }
}

/// Performs argument validation and extracts a reference to a Wrap from the supplied `file`,
/// iff that file is one we created earlier in `create_wrap_file`.
fn with_wrap_helper(file: *mut bindings::file, f: impl FnOnce(&Wrap) -> Result) -> Result {
    if file.is_null() {
        return Err(EBADF);
    }

    // SAFETY: `file` is guaranteed to be a valid pointer to a `struct file` by the C API contract.
    let file = unsafe { File::from_raw_file(file) };

    let Some(wrap) = WRAP_FOPS.borrow_private(file) else {
        return Err(EBADF);
    };

    f(&wrap)
}

#[export]
/// # Safety
///
/// - `file` must be a valid, non-null pointer to a live C `struct file` created by this driver.
/// - `dev` must be a valid pointer to a live C `struct device` or null (handled gracefully).
/// - `mappable` must be a valid pointer to a live C `struct wrapfd_mappable`.
/// - The caller must ensure `file`, `dev` and `mappable` remain allocated for the duration of
///   this call.
unsafe extern "C" fn rust_wrapfd_get_mappable(
    file: *mut bindings::file,
    dev: *mut bindings::device,
    mappable: *mut bindings::wrapfd_mappable,
) -> ffi::c_int {
    let result = with_wrap_helper(file, |wrap| {
        if dev.is_null() {
            return Err(ENODEV);
        }

        if mappable.is_null() {
            return Err(EINVAL);
        }

        let mut guard = wrap.inner.lock();

        // SAFETY: `dev` is verified non-null and points to a valid C `struct device`. `get_device`
        // safely increments its reference count.
        let device = unsafe { device::Device::get_device(dev) };

        if guard.has_owner() && !guard.owned_by_device(&device) && !guard.owned_by_current_task() {
            return Err(EBUSY);
        }

        let Some(ref content) = guard.content else {
            return Err(ENOENT);
        };

        // We acquire an additional reference on `dmabuf` here that will be released in a matching
        // call to `wrapfd_put_mappable`.
        content.dmabuf.inc_ref();

        // SAFETY: `mappable` is a valid, writable pointer to `struct wrapfd_mappable` per caller
        // contract.
        unsafe {
            (*mappable).dmabuf = content.dmabuf.as_ptr();
        }

        guard.generate_event(uapi::WRAPFD_EVENT_MAP);

        guard.num_mappable_refs += 1;

        Ok(())
    });

    match result {
        Ok(()) => 0,
        Err(err) => err.to_errno(),
    }
}

#[export]
/// # Safety
///
/// - `file` must be a valid, non-null pointer to a live C `struct file` created by this driver.
/// - `dev` must be a valid pointer to a live C `struct device` or null (handled gracefully).
/// - `mappable` must be a valid pointer to a live C `struct wrapfd_mappable`.
/// - The caller must ensure `file`, `dev` and `mappable` remain allocated for the duration of
///   this call.
unsafe extern "C" fn rust_wrapfd_put_mappable(
    file: *mut bindings::file,
    dev: *mut bindings::device,
    mappable: *mut bindings::wrapfd_mappable,
) -> ffi::c_int {
    let result = with_wrap_helper(file, |wrap| {
        if dev.is_null() {
            return Err(ENODEV);
        }

        if mappable.is_null() {
            return Err(EINVAL);
        }

        let mut guard = wrap.inner.lock();

        let Some(ref content) = guard.content else {
            // This really should not happen as `wrapfd_get_mappable` would've failed.
            return Err(EINVAL);
        };

        // SAFETY: `mappable` is a valid pointer to `struct wrapfd_mappable` per caller contract.
        if content.dmabuf.as_ptr() != unsafe { (*mappable).dmabuf } {
            return Err(EINVAL);
        }

        if warn_on!(guard.num_mappable_refs == 0) {
            return Err(EINVAL);
        }

        // SAFETY: We've acquired an extra reference in `wrapfd_get_mappable` that we now no
        // longer need. We retain our own reference to `content.dmabuf` through ARef<>.
        unsafe {
            <DmaBuf as AlwaysRefCounted>::dec_ref(NonNull::from(&*content.dmabuf));
        }
        guard.generate_event(uapi::WRAPFD_EVENT_UNMAP);

        guard.num_mappable_refs -= 1;

        Ok(())
    });

    match result {
        Ok(()) => 0,
        Err(err) => err.to_errno(),
    }
}

struct ListenerHandle {
    info: Arc<ContentListeners>,
    listener: Arc<Listener>,
}

#[export]
/// # Safety
///
/// - `file` must be a valid, non-null pointer to a live C `struct file` created by this driver.
/// - `dev` must be a valid pointer to a live C `struct device` or null (handled gracefully).
/// - `ops` must be a valid pointer to a live C `struct wrapfd_listener_operations`.
/// - The caller must ensure `file` and `dev` remain allocated for the duration of this call.
/// - `ops` must remain allocated and `param` valid until a matching, successful (i.e. return
///   value 0) call to `wrapfd_del_listener`.
unsafe extern "C" fn rust_wrapfd_add_listener(
    file: *mut bindings::file,
    dev: *mut bindings::device,
    ops: *const bindings::wrapfd_listener_operations,
    param: *mut ffi::c_void,
    handlep: *mut *mut ffi::c_void,
) -> ffi::c_int {
    let result = with_wrap_helper(file, |wrap| {
        if dev.is_null() {
            return Err(ENODEV);
        }

        if ops.is_null() || handlep.is_null() {
            return Err(EINVAL);
        }

        // SAFETY: We've previously verified that `ops` is a non-null pointer, the contract for
        // `wrapfd_add_listener` requires `ops` to point to a valid `struct
        // wrapfd_listener_operation` and remain valid for as long as the listener is
        // registered.
        if unsafe { (*ops).on_content_release }.is_none() {
            return Err(EINVAL);
        }

        // We allocate the box first because adding the listener first would be irreversible
        // if the box allocation later failed.
        let handle = KBox::<ListenerHandle>::new_uninit(GFP_KERNEL)?;

        let mut guard = wrap.inner.lock();

        // SAFETY: `dev` is verified non-null and points to a valid C `struct device`.
        // `get_device` safely increments its reference count.
        let device = unsafe { device::Device::get_device(dev) };

        if guard.has_owner() && !guard.owned_by_device(&device) && !guard.owned_by_current_task() {
            return Err(EBUSY);
        }

        let Some(content) = &guard.content else {
            return Err(ENOENT);
        };

        let listener = content.listeners.add_listener(ops, param)?;

        let handle = Box::into_pin(Box::write(
            handle,
            ListenerHandle {
                info: Arc::clone(&content.listeners),
                listener,
            },
        ));

        // SAFETY: We've verified that `handlep` is a non-null pointer, per function
        // contract it points to writable memory and can store a `*mut c_void`.
        unsafe {
            *handlep = handle.into_foreign().cast_mut();
        }

        Ok(())
    });

    match result {
        Ok(()) => 0,
        Err(err) => err.to_errno(),
    }
}

#[export]
/// # Safety
///
/// - `handle` must be null or be a raw pointer previously returned by `wrapfd_add_listener` and
/// must not have been an argument to a successful call to `wrapfd_del_listener` before. Similarly
/// concurrent calls to `wrapfd_del_listener` with the same `handle` are disallowed.
unsafe extern "C" fn rust_wrapfd_del_listener(handle: *mut ffi::c_void) -> ffi::c_int {
    if handle.is_null() {
        return EINVAL.to_errno();
    }

    // SAFETY: By function contract `handle` was returned from `wrapfd_add_listener` which
    // obtained it from `Pin::<KBox<ListenerHandle>>::into_foreign()`. Also by function contract
    // it is still "foreign-owned".
    let listener_handle = unsafe { Pin::<KBox<ListenerHandle>>::borrow(handle) };

    match listener_handle
        .info
        .remove_listener(&listener_handle.listener)
    {
        Ok(()) => {
            // SAFETY: By function contract `handle` was returned from `wrapfd_add_listener` which
            // obtained it from `Pin::<KBox<ListenerHandle>>::into_foreign()`. Also by function
            // contract it is still "foreign-owned".
            _ = unsafe { Pin::<KBox<ListenerHandle>>::from_foreign(handle) };
            0
        }
        Err(err) => err.to_errno(),
    }
}

#[export]
/// Acquires ownership of the wrap on behalf of `dev`.
///
/// Unless already owned by `dev`, the wrap must be non-empty, unmapped, not in use, and not owned
/// by another task or device for this function to succeed.
///
/// On success, 0 is returned, and `dev` owns the wrap. On failure, a negative error code is
/// returned, and the wrap is not owned by `dev`.
///
/// # Safety
///
/// - `file` must be NULL or a valid pointer to a live C `struct file` for the duration of this
///   call.
/// - `dev` must be NULL or a valid pointer to a live C `struct device` for the duration of this
///   call.
unsafe extern "C" fn rust_wrapfd_acquire_ownership(
    file: *mut bindings::file,
    dev: *mut bindings::device,
) -> ffi::c_int {
    let result = with_wrap_helper(file, |wrap| {
        if dev.is_null() {
            return Err(ENODEV);
        }

        let mut guard = wrap.inner.lock();

        // SAFETY: `dev` is verified non-null and points to a valid C `struct device`. `get_device`
        // safely increments its reference count.
        let device = unsafe { device::Device::get_device(dev) };

        if guard.has_owner() {
            if guard.owned_by_device(&device) {
                return Ok(());
            } else {
                return Err(EBUSY);
            }
        }

        if guard.content.is_none() {
            return Err(ENOENT);
        }

        if matches!(guard.state, WrapState::InUse(_)) || guard.is_mapped_or_notify_unmapped() {
            return Err(EINVAL);
        }

        guard.owner = WrapOwner::Device(device);
        guard.generate_event(uapi::WRAPFD_EVENT_OWN);
        Ok(())
    });

    match result {
        Ok(()) => 0,
        Err(err) => err.to_errno(),
    }
}

#[export]
/// Releases ownership of the wrap on behalf of `dev`.
///
/// The wrap must be owned by `dev` for this function to succeed.
///
/// On success, 0 is returned, and `dev` no longer owns the wrap. On failure, a negative error code
/// is returned, and the wrap's ownership state remains unchanged.
///
/// # Safety
///
/// - `file` must be NULL or a valid pointer to a live C `struct file` for the duration of this
///   call.
/// - `dev` must be NULL or a valid pointer to a live C `struct device` for the duration of this
///   call.
unsafe extern "C" fn rust_wrapfd_release_ownership(
    file: *mut bindings::file,
    dev: *mut bindings::device,
) -> ffi::c_int {
    let result = with_wrap_helper(file, |wrap| {
        if dev.is_null() {
            return Err(ENODEV);
        }

        let mut guard = wrap.inner.lock();

        // SAFETY: `dev` is verified non-null and points to a valid C `struct device`. `get_device`
        // safely increments its reference count.
        let device = unsafe { device::Device::get_device(dev) };

        if !guard.owned_by_device(&device) {
            return Err(EBUSY);
        }

        guard.reset_owner();

        Ok(())
    });

    match result {
        Ok(()) => 0,
        Err(err) => err.to_errno(),
    }
}

#[cfg(CONFIG_KUNIT)]
#[export]
/// Empties the wrap on behalf of `dev` like `WRAPFD_DEV_IOC_EMPTY` does for its owner task, for
/// the wrapfd KUnit test.
///
/// Returns 0 on success, or a negative errno on failure:
/// - `EBADF`: `file` is NULL or not a wrap file.
/// - `ENODEV`: `dev` is NULL.
/// - `EBUSY`: the wrap is owned by neither `dev` nor the current task.
/// - `EINVAL`: the wrap is in use or mapped.
/// - `ENOENT`: the wrap is empty.
///
/// # Safety
///
/// - `file` must be NULL or a valid pointer to a live C `struct file`.
/// - `dev` must be NULL or a valid pointer to a live C `struct device`.
unsafe extern "C" fn rust_empty_wrapfd(
    file: *mut bindings::file,
    dev: *mut bindings::device,
) -> ffi::c_int {
    let result = with_wrap_helper(file, |wrap| {
        if dev.is_null() {
            return Err(ENODEV);
        }

        // SAFETY: `dev` is verified non-null and points to a valid C `struct device`. `get_device`
        // safely increments its reference count.
        let device = unsafe { device::Device::get_device(dev) };

        // Drop the content only after releasing the lock, as dropping it notifies the listeners.
        let _content = {
            let mut guard = wrap.inner.lock();

            if !guard.owned_by_device(&device) && !guard.owned_by_current_task() {
                return Err(EBUSY);
            }

            if matches!(guard.state, WrapState::InUse(_)) || guard.is_mapped_or_notify_unmapped() {
                return Err(EINVAL);
            }

            guard.content.take().ok_or(ENOENT)?
        };

        Ok(())
    });

    match result {
        Ok(()) => 0,
        Err(err) => err.to_errno(),
    }
}

#[export]
/// # Safety
///
/// - `file` must be NULL or a valid pointer to a live C `struct file` for the duration of this
///   call.
unsafe extern "C" fn rust_is_wrapfd_file(file: *mut bindings::file) -> bool {
    if file.is_null() {
        return false;
    }

    // SAFETY: `file` is verified non-null and guaranteed by the caller to point to a live
    // `struct file` for the duration of this call.
    let file = unsafe { LocalFile::from_raw_file(file) };
    WRAP_FOPS.borrow_private(file).is_some()
}

/// # Safety
///
/// - `file` must be NULL or a valid pointer to a live C `struct file` for the duration of this
///   call.
/// - `dev` must be NULL or a valid pointer to a live C `struct device` for the duration of this
///   call.
unsafe fn wrapfd_set_guest_policy(
    file: *mut bindings::file,
    dev: *mut bindings::device,
    allow: AllowState,
) -> ffi::c_int {
    let result = with_wrap_helper(file, |wrap| {
        if dev.is_null() {
            return Err(ENODEV);
        }

        // SAFETY: `dev` is verified non-null and points to a valid C `struct device`. `get_device`
        // safely increments its reference count.
        let device = unsafe { device::Device::get_device(dev) };

        wrap.allow_guests(Caller::Device(device), allow)
    });

    match result {
        Ok(()) => 0,
        Err(err) => err.to_errno(),
    }
}

#[export]
/// # Safety
///
/// - `file` must be NULL or a valid pointer to a live C `struct file` for the duration of this
///   call.
/// - `dev` must be NULL or a valid pointer to a live C `struct device` for the duration of this
///   call.
unsafe extern "C" fn rust_wrapfd_allow_guests(
    file: *mut bindings::file,
    dev: *mut bindings::device,
) -> ffi::c_int {
    // SAFETY: The caller guarantees `file` and `dev` are NULL or valid pointers to live objects
    // for the duration of this call.
    unsafe { wrapfd_set_guest_policy(file, dev, AllowState::AllowGuests) }
}

#[export]
/// # Safety
///
/// - `file` must be NULL or a valid pointer to a live C `struct file` for the duration of this
///   call.
/// - `dev` must be NULL or a valid pointer to a live C `struct device` for the duration of this
///   call.
unsafe extern "C" fn rust_wrapfd_prohibit_guests(
    file: *mut bindings::file,
    dev: *mut bindings::device,
) -> ffi::c_int {
    // SAFETY: The caller guarantees `file` and `dev` are NULL or valid pointers to live objects
    // for the duration of this call.
    unsafe { wrapfd_set_guest_policy(file, dev, AllowState::ProhibitGuests) }
}
