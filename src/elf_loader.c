#include "linuxemu.h"
#include "thumb_decode.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int range_in_file(Elf32_Off offset, Elf32_Word length, off_t file_size)
{
    return file_size >= 0 && (uint64_t)offset <= (uint64_t)file_size &&
        (uint64_t)length <= (uint64_t)file_size - (uint64_t)offset;
}

static int valid_alignment(Elf32_Word alignment)
{
    return alignment == 0 || alignment == 1 ||
        (alignment & (alignment - 1u)) == 0;
}

static int validate_program_header(const Elf32_Phdr *header, off_t file_size)
{
    if (header->p_type == PT_LOAD && header->p_memsz != 0) {
        if (header->p_memsz < header->p_filesz ||
            (header->p_filesz != 0 &&
                !range_in_file(header->p_offset, header->p_filesz,
                    file_size)) ||
            !valid_alignment(header->p_align) ||
            (header->p_align > 1 &&
                ((header->p_vaddr - header->p_offset) &
                    (header->p_align - 1u)) != 0) ||
            (header->p_flags & ~(PF_R | PF_W | PF_X)) != 0 ||
            (header->p_flags & (PF_W | PF_X)) == (PF_W | PF_X)) {
            errno = ENOEXEC;
            return -1;
        }
    } else if (header->p_type == PT_INTERP &&
        !range_in_file(header->p_offset, header->p_filesz, file_size)) {
        errno = ENOEXEC;
        return -1;
    }
    return 0;
}

static int safe_interpreter_path(const char *path)
{
    const char *component;

    if (path == 0 || path[0] != '/' || path[1] == '\0' ||
        path[strlen(path) - 1] == '/') return 0;
    for (component = path + 1; *component != '\0';) {
        const char *end = strchr(component, '/');
        size_t length = end == 0 ? strlen(component) : (size_t)(end - component);
        if (length == 0 || (length == 1 && component[0] == '.') ||
            (length == 2 && component[0] == '.' && component[1] == '.')) {
            return 0;
        }
        if (end == 0) break;
        component = end + 1;
    }
    return 1;
}

static int section_in_executable_load(const Elf32_Shdr *section,
    const Elf32_Phdr *program_headers, size_t program_header_count)
{
    size_t i;
    for (i = 0; i < program_header_count; ++i) {
        const Elf32_Phdr *header = &program_headers[i];
        Elf32_Addr address_delta;
        Elf32_Off file_delta;
        if (header->p_type != PT_LOAD || (header->p_flags & PF_X) == 0 ||
            section->sh_addr < header->p_vaddr ||
            section->sh_offset < header->p_offset) continue;
        address_delta = section->sh_addr - header->p_vaddr;
        file_delta = section->sh_offset - header->p_offset;
        if (address_delta == file_delta && file_delta <= header->p_filesz &&
            section->sh_size <= header->p_filesz - file_delta) return 1;
    }
    return 0;
}

static int patch_executable_sections(int fd, const Elf32_Ehdr *elf_header,
    const Elf32_Phdr *program_headers, uintptr_t load_bias, off_t file_size)
{
    Elf32_Shdr *sections;
    struct mapping_symbol *symbols = 0;
    size_t symbol_count = 0;
    size_t table_size;
    size_t i;
    size_t executable_sections = 0;
    size_t sites_before = arm_patch_count();
    int result = -1;

    if (elf_header->e_shnum == 0 ||
        elf_header->e_shentsize != sizeof(Elf32_Shdr) ||
        elf_header->e_shoff > (Elf32_Off)file_size) {
        errno = ENOEXEC;
        return -1;
    }
    table_size = (size_t)elf_header->e_shnum * sizeof(Elf32_Shdr);
    if (table_size > (size_t)file_size - elf_header->e_shoff) {
        errno = ENOEXEC;
        return -1;
    }
    sections = malloc(table_size);
    if (sections == 0 || read_exact_at(fd, sections, table_size,
            (off64_t)elf_header->e_shoff) != 0) {
        free(sections);
        return -1;
    }
    if (arm_mapping_symbols_load(fd, sections, elf_header->e_shnum,
            (uint64_t)file_size, &symbols, &symbol_count) != 0)
        goto done;
    for (i = 0; i < elf_header->e_shnum; ++i) {
        uintptr_t start;
        Elf32_Shdr *section = &sections[i];

        if ((section->sh_flags & SHF_EXECINSTR) == 0 || section->sh_size == 0)
            continue;
        if (section->sh_type != SHT_PROGBITS ||
            !range_in_file(section->sh_offset, section->sh_size, file_size) ||
            !valid_alignment(section->sh_addralign) ||
            (section->sh_flags & SHF_WRITE) != 0 ||
            !section_in_executable_load(section, program_headers,
                elf_header->e_phnum) ||
            load_bias > UINTPTR_MAX - section->sh_addr) {
            errno = ENOEXEC;
            goto done;
        }
        start = load_bias + section->sh_addr;
        /* Halfword-aligned: Thumb code can end on a halfword. ARM runs
           are word-aligned by arm_patch_code_runs itself. */
        if ((start & 1u) != 0 || (section->sh_size & 1u) != 0 ||
            !guest_memory_is_executable(start, section->sh_size) ||
            arm_patch_code_runs(start, section->sh_size, load_bias, symbols,
                symbol_count) != 0) {
            if (errno == 0) errno = ENOEXEC;
            goto done;
        }
        executable_sections++;
    }
    if (executable_sections == 0) {
        errno = ENOEXEC;
        goto done;
    }
    arm_patch_report(fd, 0, (uint64_t)file_size,
        arm_patch_count() - sites_before);
    result = 0;
done:
    free(symbols);
    free(sections);
    return result;
}

static int load_elf_object(const char *path, uintptr_t dynamic_bias,
    int allow_executable, struct elf_object *object,
    char *interpreter, size_t interpreter_capacity)
{
    Elf32_Ehdr elf_header;
    Elf32_Phdr *program_headers = 0;
    struct stat64 file_status;
    struct guest_mapping_source file_identity;
    size_t headers_size;
    size_t i;
    size_t attempt;
    size_t interpreter_count = 0;
    int fd = -1;
    int result = -1;
    uintptr_t load_bias = 0;
    uintptr_t data_end = 0;
    static const uintptr_t main_biases[] = {
        0x20000000u, 0x30000000u, 0x40000000u, 0x50000000u
    };
    static const uintptr_t interpreter_biases[] = {
        0x60000000u, 0x50000000u, 0x40000000u, 0x30000000u
    };
    const uintptr_t *biases = dynamic_bias == INTERPRETER_BIAS ?
        interpreter_biases : main_biases;
    size_t bias_count;

    memset(object, 0, sizeof(*object));
    if (interpreter != 0 && interpreter_capacity != 0) interpreter[0] = '\0';
    fd = open(path, O_RDONLY);
    if (fd < 0 || fstat64(fd, &file_status) != 0 || file_status.st_size < 0 ||
        (uint64_t)file_status.st_size > SIZE_MAX ||
        read_exact_at(fd, &elf_header, sizeof(elf_header), 0) != 0 ||
        guest_memory_source_from_fd(fd, path, &file_identity) != 0) goto done;

    if (memcmp(elf_header.e_ident, ELFMAG, SELFMAG) != 0 ||
        elf_header.e_ident[EI_CLASS] != ELFCLASS32 ||
        elf_header.e_ident[EI_DATA] != ELFDATA2LSB ||
        elf_header.e_ident[EI_VERSION] != EV_CURRENT ||
        elf_header.e_version != EV_CURRENT ||
        elf_header.e_machine != EM_ARM ||
        (elf_header.e_type != ET_DYN &&
            !(allow_executable && elf_header.e_type == ET_EXEC)) ||
        elf_header.e_ehsize != sizeof(Elf32_Ehdr) ||
        elf_header.e_phentsize != sizeof(Elf32_Phdr) ||
        elf_header.e_phnum == 0 || elf_header.e_phnum > MAX_LOAD_SEGMENTS ||
        elf_header.e_phoff > (Elf32_Off)file_status.st_size) {
        errno = ENOEXEC;
        goto done;
    }
    headers_size = (size_t)elf_header.e_phnum * sizeof(Elf32_Phdr);
    if (headers_size > (size_t)file_status.st_size - elf_header.e_phoff) {
        errno = ENOEXEC;
        goto done;
    }
    program_headers = malloc(headers_size);
    if (program_headers == 0 || read_exact_at(fd, program_headers,
            headers_size, (off64_t)elf_header.e_phoff) != 0) goto done;

    for (i = 0; i < elf_header.e_phnum; ++i) {
        if (validate_program_header(&program_headers[i], file_status.st_size) != 0)
            goto done;
        if (program_headers[i].p_type == PT_INTERP) interpreter_count++;
    }
    /* Loading the interpreter itself (interpreter == 0): its own PT_INTERP
       is ignored, as Linux's load_elf_interp does. Android's linker names
       itself there so it can also be run directly. */
    if (interpreter == 0) interpreter_count = 0;
    if (interpreter_count > 1) {
        errno = ENOEXEC;
        goto done;
    }
    bias_count = elf_header.e_type == ET_DYN ?
        ARRAY_COUNT(main_biases) : 1;
    for (i = 0; i < elf_header.e_phnum; ++i) {
        Elf32_Phdr *header = &program_headers[i];
        if (header->p_type == PT_INTERP && interpreter != 0) {
            if (header->p_filesz < 2 || header->p_filesz > interpreter_capacity ||
                read_exact_at(fd, interpreter, header->p_filesz,
                    (off64_t)header->p_offset) != 0 ||
                interpreter[header->p_filesz - 1] != '\0' ||
                memchr(interpreter, '\0', header->p_filesz - 1) != 0 ||
                !safe_interpreter_path(interpreter)) {
                errno = ENOEXEC;
                goto done;
            }
        }
    }

    for (attempt = 0; attempt < bias_count; ++attempt) {
        size_t loads_before = guest_memory_segment_count();
        size_t patches_before = arm_patch_count();
        int saved_errno;
        load_bias = elf_header.e_type == ET_DYN ? biases[attempt] : 0;
        data_end = 0;
        for (i = 0; i < elf_header.e_phnum; ++i) {
            Elf32_Phdr *header = &program_headers[i];
            if (header->p_type == PT_LOAD && header->p_memsz != 0 &&
                guest_memory_map_load_segment(fd, header, load_bias,
                    file_status.st_size, &file_identity) != 0) break;
            if (header->p_type == PT_LOAD && header->p_memsz != 0 &&
                load_bias + header->p_vaddr + header->p_memsz > data_end)
                data_end = load_bias + header->p_vaddr + header->p_memsz;
        }
        if (i == elf_header.e_phnum &&
            guest_memory_segment_count() != loads_before &&
            patch_executable_sections(fd, &elf_header, program_headers,
                load_bias, file_status.st_size) == 0 &&
            load_bias <= UINTPTR_MAX - elf_header.e_entry) break;
        if (errno == 0) errno = ENOEXEC;
        saved_errno = errno;
        if (getenv("LINUXEMU_VERBOSE") != 0 || runtime_trace_enabled())
            fprintf(stderr, "linuxemu: load bias=%p failed: %s\n",
                (void *)load_bias, strerror(saved_errno));
        arm_patch_rollback(patches_before);
        guest_memory_rollback(loads_before);
        errno = saved_errno;
        if (elf_header.e_type != ET_DYN || saved_errno != EEXIST)
            goto done;
    }
    if (attempt == bias_count) {
        errno = EEXIST;
        goto done;
    }

    object->entry = load_bias + elf_header.e_entry;
    object->load_bias = load_bias;
    object->program_header_size = elf_header.e_phentsize;
    object->program_header_count = elf_header.e_phnum;
    object->data_end = data_end;
    /* Linux's start_code/end_code: over the executable PT_LOAD segments,
       the lowest p_vaddr and the highest p_vaddr + p_filesz. */
    for (i = 0; i < elf_header.e_phnum; ++i) {
        Elf32_Phdr *header = &program_headers[i];
        uintptr_t start, end;
        if (header->p_type != PT_LOAD || header->p_memsz == 0 ||
                (header->p_flags & PF_X) == 0)
            continue;
        start = load_bias + header->p_vaddr;
        end = start + header->p_filesz;
        if (object->code_end == 0 || start < object->code_start)
            object->code_start = start;
        if (end > object->code_end) object->code_end = end;
    }
    for (i = 0; i < elf_header.e_phnum; ++i) {
        Elf32_Phdr *header = &program_headers[i];
        Elf32_Off delta;
        if (header->p_type != PT_LOAD || elf_header.e_phoff < header->p_offset)
            continue;
        delta = elf_header.e_phoff - header->p_offset;
        if (delta <= header->p_filesz &&
            headers_size <= header->p_filesz - delta) {
            object->program_headers = load_bias + header->p_vaddr + delta;
            break;
        }
    }
    result = 0;
done:
    free(program_headers);
    if (fd >= 0) close(fd);
    return result;
}

int load_guest_image(const char *path, struct guest_image *image)
{
    struct elf_object main_object;
    struct elf_object interpreter_object;
    char interpreter[PATH_MAX];
    char interpreter_path[PATH_MAX];
    size_t loads_before = guest_memory_segment_count();
    size_t patches_before = arm_patch_count();

    memset(image, 0, sizeof(*image));
    if (load_elf_object(path, MAIN_ET_DYN_BIAS, 1, &main_object,
            interpreter, sizeof(interpreter)) != 0) goto fail;
    image->entry = main_object.entry;
    image->start_entry = main_object.entry;
    image->program_headers = main_object.program_headers;
    image->program_header_size = main_object.program_header_size;
    image->program_header_count = main_object.program_header_count;
    image->initial_brk = main_object.data_end;
    image->start_code = main_object.code_start;
    image->end_code = main_object.code_end;

    if (interpreter[0] != '\0') {
        if (guest_path_resolve(interpreter, 0, interpreter_path,
                sizeof(interpreter_path)) != 0 ||
            load_elf_object(interpreter_path, INTERPRETER_BIAS, 0,
                &interpreter_object, 0, 0) != 0) goto fail;
        image->start_entry = interpreter_object.entry;
        image->interpreter_base = interpreter_object.load_bias;
    }

    if (arm_patch_count() == 0 ||
        /* Bit 0 of an entry point selects Thumb state. */
        !guest_memory_is_executable(image->entry & ~(uintptr_t)1u, 2) ||
        !guest_memory_is_executable(image->start_entry & ~(uintptr_t)1u, 2) ||
        guest_brk_initialize(image->initial_brk) != 0 ||
        guest_memory_finalize() != 0) {
        if (errno == 0) errno = ENOEXEC;
        goto fail;
    }
    return 0;

fail:
    {
        int saved_errno = errno;
        arm_patch_rollback(patches_before);
        guest_memory_rollback(loads_before);
        errno = saved_errno;
    }
    return -1;
}
