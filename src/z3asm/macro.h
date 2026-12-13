#pragma once

void startmacro(const char * line, bool org_override = false);
void tomacro(const char * line, unsigned char line_meta = 0);
void endmacro(bool insert);
void callmacro(const char * data);
string replace_macro_args(const char* line);

extern int macrorecursion;
extern int calledmacros;
extern int reallycalledmacros;
extern bool inmacro;
extern int numvarargs;

extern string defining_macro_name;

struct macrodata
{
	autoarray<string> lines;
	autoarray<unsigned char> line_meta;
	int numlines;
	int startline;
	const char * fname;
	const char * const* arguments;
	const char *arguments_buffer;
	int numargs;
	bool variadic;
	bool org_override;
	const macrodata* parent_macro;
	int parent_macro_num_varargs;
};

void freemacro(macrodata* & macro);

extern assocarr<macrodata*> macros;
extern macrodata* current_macro;
extern const char* const* current_macro_args;
extern int current_macro_numargs;
