#include "source_pipeline.h"

#include "asar.h"

#include "assembleblock.h"
#include "line_logic.h"
#include "macro.h"

struct sourcefile
{
	char* data;
	char** contents;
	unsigned char* line_meta;
	int numlines;
};

static assocarr<sourcefile> filecontents;

#define cfree(x) free((void*)x)
static void clearfile(const string & key, sourcefile& filecontent)
{
	(void)key;
	cfree(filecontent.data);
	cfree(filecontent.contents);
	cfree(filecontent.line_meta);
}
#undef cfree

static bool is_tag_ident_char(unsigned char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		(c >= '0' && c <= '9') || c == '_' || c == '-';
}

static bool text_has_org_override(const char* text, size_t len)
{
	static const char kTag[] = "@org-override";
	static const size_t kTagLen = sizeof(kTag) - 1;
	if (!text || len < kTagLen) return false;
	for (size_t i = 0; i + kTagLen <= len; ++i)
	{
		if (text[i] != '@') continue;
		if (i > 0 && is_tag_ident_char((unsigned char)text[i - 1])) continue;
		bool match = true;
		for (size_t j = 1; j < kTagLen; ++j)
		{
			unsigned char a = (unsigned char)text[i + j];
			if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
			if (a != (unsigned char)kTag[j])
			{
				match = false;
				break;
			}
		}
		if (!match) continue;
		if (i + kTagLen < len && is_tag_ident_char((unsigned char)text[i + kTagLen])) continue;
		return true;
	}
	return false;
}

// Returns true if a file is protected via
// an "includeonce".
bool file_included_once(const char* file)
{
	for (int i = 0; i < includeonce.count; ++i)
	{
		if (includeonce[i] == file)
		{
			return true;
		}
	}

	return false;
}

void assemblefile(const char * filename)
{
	incsrcdepth++;
	string absolutepath = filesystem->create_absolute_path(get_current_file_name(), filename);

	if (file_included_once(absolutepath))
	{
		return;
	}

	callstack_push cs_push(callstack_entry_type::FILE, absolutepath);
	ScopedPendingOrgOverride pending_override_scope;
	ScopedLineOrgOverride line_override_scope(false);
	ScopedFileOrgOverride file_override_scope;

	sourcefile file;
	file.contents = nullptr;
	file.line_meta = nullptr;
	file.numlines = 0;
	int startif=numif;
	if (!filecontents.exists(absolutepath))
	{
		char * temp = readfile(absolutepath, "");
		if (!temp)
		{
			asar_throw_error(0, error_type_null, vfile_error_to_error_id(asar_get_last_io_error()), filename);

			return;
		}
		sourcefile& newfile = filecontents.create(absolutepath);
		int total_lines = 0;
		newfile.contents = split(temp, '\n', &total_lines);
		newfile.line_meta = (unsigned char*)calloc((size_t)(total_lines > 0 ? total_lines : 1), sizeof(unsigned char));
		newfile.data = temp;
		for (int i=0;newfile.contents[i];i++)
		{
			newfile.numlines++;
			char * line = newfile.contents[i];
			int i_temp = i;
			char * comment;
			while((comment = strqchr(line, ';'))) {
				if(comment[1] == '[' && comment[2] == '[') {
					newfile.line_meta[i] |= kLineMetaHasComment;
					// block comment - find where it ends
					char* theline = comment + 3;
					char* comment_end = strstr(theline, "]]");
					if (comment_end != nullptr) {
						if (text_has_org_override(theline, (size_t)(comment_end - theline))) {
							newfile.line_meta[i] |= kLineMetaOrgOverride;
						}
					} else {
						if (text_has_org_override(theline, strlen(theline))) {
							newfile.line_meta[i] |= kLineMetaOrgOverride;
						}
					}
					while(comment_end == nullptr) {
						i_temp++;
						char* new_line = newfile.contents[i_temp];
						if(new_line == nullptr) {
							callstack_push cs_push(callstack_entry_type::LINE, line, i);
							asar_throw_error(0, error_type_null, error_id_unclosed_block_comment);
							// make sure this line is still parsed correctly
							*comment = 0;
							// but don't go looking at any other lines
							goto break_outer;
						}
						newfile.line_meta[i_temp] |= kLineMetaHasComment;
						comment_end = strstr(new_line, "]]");
						size_t seg_len = comment_end ? (size_t)(comment_end - new_line) : strlen(new_line);
						if (text_has_org_override(new_line, seg_len)) {
							newfile.line_meta[i] |= kLineMetaOrgOverride;
						}
						// this line is itself part of the comment, so ignore it
						//new_line[0] = 0;
						// except not like that^, because that will break the
						// memmove below
						static char junk[]="";
						// using a static here should be fine, since if the line
						// doesn't contain ',' or '\' we won't go mutating it
						newfile.contents[i_temp] = junk;
					}
					// comment_end+2 is a valid pointer, since comment_end is
					// guaranteed to start with ]]
					comment_end += 2;
					// stitch together the part of the line before the comment,
					// and the part of the line after it
					memmove(comment, comment_end, strlen(comment_end) + 1);
					// and then recheck for ; in the line again...
				} else {
					newfile.line_meta[i] |= kLineMetaHasComment;
					if (text_has_org_override(comment + 1, strlen(comment + 1))) {
						newfile.line_meta[i] |= kLineMetaOrgOverride;
					}
					*comment = 0;
				}
			}
		break_outer:
			if (!confirmquotes(line)) {
				callstack_push cs_push(callstack_entry_type::LINE, line, i);
				asar_throw_error(0, error_type_null, error_id_mismatched_quotes);
				line[0] = '\0';
			}
			newfile.contents[i] = strip_whitespace(line);
		}
		for(int i=0;newfile.contents[i];i++)
		{
			char* line = newfile.contents[i];
			if(!*line) continue;
			for (int j=1;line[strlen(line) - 1] == ',' && newfile.contents[i+j];j++)
			{
				// not using strcat because the source and dest overlap here
				char* otherline = newfile.contents[i+j];
				char* line_end = line + strlen(line);
				while(*otherline) *line_end++ = *otherline++;
				*line_end = '\0';
				newfile.line_meta[i] |= newfile.line_meta[i+j];
				newfile.line_meta[i+j] = 0;
				static char nullstr[]="";
				newfile.contents[i+j]=nullstr;
			}
		}
		file = newfile;
	} else { // filecontents.exists(absolutepath)
		file = filecontents.find(absolutepath);
	}
	asarverallowed=true;
	for (int i=0;file.contents[i] && i<file.numlines;i++)
	{
		string connectedline;
		int skiplines = getconnectedlines<char**>(file.contents, i, connectedline);
		unsigned char meta = 0;
		if (file.line_meta)
		{
			for (int k = 0; k <= skiplines && (i + k) < file.numlines; ++k)
			{
				meta |= file.line_meta[i + k];
			}
		}

		bool was_loop_end = do_line_logic(connectedline, absolutepath, i, meta);
		i += skiplines;

		// if a loop ended on this line, should it run again?
		if (was_loop_end && whilestatus[numif].cond)
			i = whilestatus[numif].startline - 1;
	}
	if (pending_org_override)
	{
		asar_throw_warning(2, warning_id_unused_org_override);
		pending_org_override = false;
	}
	while (in_macro_def > 0)
	{
		asar_throw_error(0, error_type_null, error_id_unclosed_macro, macro_defs[in_macro_def-1].data());
		if (!pass && in_macro_def == 1) endmacro(false);
		in_macro_def--;
		macro_defs.remove(in_macro_def);
	}
	while (in_hook_def > 0)
	{
		asar_throw_error(0, error_type_null, error_id_hook_without_endhook);
		in_hook_def--;
		hook_defs.remove(in_hook_def);
	}
	if (numif!=startif)
	{
		numif=startif;
		numtrue=startif;
		asar_throw_error(0, error_type_null, error_id_unclosed_if);
	}
	incsrcdepth--;
}

void reset_source_file_cache()
{
	filecontents.each(clearfile);
	filecontents.reset();
}
