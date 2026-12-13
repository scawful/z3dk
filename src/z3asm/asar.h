#if (defined(__sun__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__APPLE__)) && !defined(linux)
#error Please use -Dlinux on non-Linux Unix-likes.
#endif

#if defined(linux) && !defined(stricmp)
#error Please use -Dstricmp=strcasecmp on Unix-like systems.
#endif

#pragma once
#define Asar

#include "assocarr.h"
#include "libstr.h"
#include "libsmw.h"
#include "errors.h"
#include "warnings.h"
#include "virtualfile.h"
#include <cstdint>

extern unsigned const char * romdata_r;
extern int romlen_r;

inline void verify_paren(autoptr<char **> &ptr)
{
	 if(!ptr) asar_throw_error(0, error_type_block, error_id_mismatched_parentheses);
}

int getlen(const char * str, bool optimizebankextraction=false);
bool is_hex_constant(const char * str);

bool validatedefinename(const char * name);

string create_symbols_file(string format, uint32_t romCrc);

void parse_std_includes(const char* textfile, autoarray<string>& outarray);
void parse_std_defines(const char* textfile);

void reseteverything();

void resolvedefines(string& out, const char * start);

int get_version_int();

bool setmapper();

void assemblefile(const char * filename);
void assembleline(const char * fname, int linenum, const char * line, int& single_line_for_tracker);

static constexpr unsigned char kLineMetaHasComment = 0x01;
static constexpr unsigned char kLineMetaOrgOverride = 0x02;

extern bool pending_org_override;
extern bool current_line_org_override;
extern bool current_line_org_override_used;
extern bool current_macro_override;
extern bool current_org_override;
extern unsigned int current_org_epoch;

struct ScopedPendingOrgOverride {
	bool prev;
	ScopedPendingOrgOverride() : prev(pending_org_override) {
		pending_org_override = false;
	}
	~ScopedPendingOrgOverride() {
		pending_org_override = prev;
	}
};

struct ScopedLineOrgOverride {
	bool prev;
	bool prev_used;
	explicit ScopedLineOrgOverride(bool value)
		: prev(current_line_org_override),
		  prev_used(current_line_org_override_used) {
		current_line_org_override = value;
		current_line_org_override_used = false;
	}
	~ScopedLineOrgOverride() {
		current_line_org_override = prev;
		current_line_org_override_used = prev_used;
	}
};

struct ScopedMacroOrgOverride {
	bool prev;
	explicit ScopedMacroOrgOverride(bool value) : prev(current_macro_override) {
		current_macro_override = value;
	}
	~ScopedMacroOrgOverride() {
		current_macro_override = prev;
	}
};

struct ScopedFileOrgOverride {
	bool prev_override;
	unsigned int prev_epoch;
	ScopedFileOrgOverride()
		: prev_override(current_org_override),
		  prev_epoch(current_org_epoch) {}
	~ScopedFileOrgOverride() {
		if (current_org_epoch == prev_epoch) {
			current_org_override = prev_override;
		} else {
			current_org_override = false;
		}
	}
};

bool do_line_logic(const char* line, const char* filename, int lineno, unsigned char line_meta = 0);

bool file_included_once(const char* file);

void get_current_line_details(string* location, string* details, bool exclude_block=false);
string get_callstack();

asar_error_id vfile_error_to_error_id(virtual_file_error vfile_error);

virtual_file_error asar_get_last_io_error();

extern volatile int recursioncount;
extern int pass;

void init_stack_use_check();
void deinit_stack_use_check();
bool have_enough_stack_left();

class recurseblock {
public:
	recurseblock()
	{
		recursioncount++;
#if !defined(_WIN32) && defined(NO_USE_THREADS)
		if(recursioncount > 500)
#else
		if(!have_enough_stack_left() || recursioncount > 5000)
#endif
			asar_throw_error(pass, error_type_fatal, error_id_recursion_limit);
	}
	~recurseblock()
	{
		recursioncount--;
	}
};

extern const int asarver_maj;
extern const int asarver_min;
extern const int asarver_bug;
extern const bool asarver_beta;

extern bool asarverallowed;

extern bool moreonline;

extern bool checksum_fix_enabled;
extern bool force_checksum_fix;

extern int incsrcdepth;

extern bool ignoretitleerrors;

extern int optimizeforbank;

extern int in_macro_def;

//this is a trick to namespace an enum to avoid name collision without too much verbosity
//could technically name the enum too but this is fine for now.
namespace optimize_dp_flag {
	enum : int {
		NONE,	//don't optimize
		RAM,	//bank 7E only (always uses dp base)
		ALWAYS	//bank 00-3F[|80] and 7E (always uses dp base)
	};
}

extern int optimize_dp;
extern int dp_base;

namespace optimize_address_flag {
	enum : int {
		DEFAULT,//simply use optimizeforbank
		RAM,	//default+bank 7E only RAM address < $2000
		MIRRORS	//ram+if optimizeforbank is 00-3F[|80] and address < $8000
	};
}

extern int optimize_address;

extern bool errored;

extern assocarr<string> clidefines;

extern virtual_filesystem* filesystem;

extern assocarr<string> defines;

extern assocarr<string> builtindefines;


namespace callstack_entry_type {
	enum e : int {
		FILE,
		MACRO_CALL,
		LINE,
		BLOCK,
	};
}

struct callstack_entry {
	callstack_entry_type::e type;
	string content;
	int lineno;
	
	callstack_entry(callstack_entry_type::e type, const char* content, int lineno)
	{
		this->type = type;
		this->content = content;
		this->lineno = lineno;
	}
	
	callstack_entry()
	{
	}
};


struct printable_callstack_entry {
	string fullpath;
	string prettypath;
	int lineno;
	string details;
};


extern autoarray<callstack_entry> callstack;
extern bool simple_callstacks;

class callstack_push {
public:
	callstack_push(callstack_entry_type::e type, const char* content, int lineno=-1)
	{
		callstack.append(callstack_entry(type, content, lineno));
	}
	
	~callstack_push()
	{
		callstack.remove(callstack.count-1);
	}
};

bool in_top_level_file();
const char* get_current_file_name();
int get_current_line();
const char* get_current_block();
bool get_outermost_macro_callsite(const char** out_file, int* out_line);

void get_full_printable_callstack(autoarray<printable_callstack_entry>* out, int indentation, bool add_lines);

#if !defined(NO_USE_THREADS) && !defined(RUN_VIA_THREAD)
// RPG Hacker: This is currently disabled for debug builds, because it causes random crashes
// when used in combination with -fsanitize=address.
#  if defined(_WIN32) && defined(NDEBUG)
#    define RUN_VIA_FIBER
#  else
#    define RUN_VIA_THREAD
#  endif
#endif
