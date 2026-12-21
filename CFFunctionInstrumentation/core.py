

"""
This files defines many core functionalities for CFFunctionInstrumentation.
"""

cffunctions_positions_file = "CFFunctionInstrumentation/CFFunctionPositions.txt"
cffunctions_positions = None


def parse_called_funcs(filename):
    print(f'Parsing {filename}')

    funcs_per_module = {}
    # open the file and read the lines
    try:
        with open(filename, 'r') as f:
            for line in f:
                splitline = line.strip().split(' ')
                if not len(splitline) == 4:
                    continue
                func = splitline[0]
                module = splitline[3]
                if module not in funcs_per_module:
                    funcs_per_module[module] = []
                funcs_per_module[module].append(func)
    except FileNotFoundError:
        print(f'File {filename} not found')
        return []

    return funcs_per_module

def prepare_func_dict(trace_file, storage_file):

    func_dict = parse_called_funcs(trace_file)

    with open(storage_file, "w") as file:
        file.write(str(func_dict))

def prepare_instrumented_per_module_file(with_compile =False):

    if with_compile:
        pass
        # Compile LLVM with an instrumented version, single threadedly
        # CMake config is something like
        # cmake ../llvm -DCMAKE_BUILD_TYPE=Release -G Ninja -DCMAKE_C_COMPILER=/home/webmiche/questions/llvm-project/build_instrumented/bin/clang -DCMAKE_CXX_COMPILER=/home/webmiche/questions/llvm-project/build_instrumented/bin/clang++ -DLLVM_ENABLE_PROJECTS="clang"

        # afterwards, move the called_functions.txt file to the curr_trace_store.txt file

    prepare_func_dict("curr_trace_store.txt", "instrumented_per_module.txt")

def prepare_positions_file(prepare_instrumented = False):
    if prepare_instrumented:
        prepare_instrumented_per_module_file()

    with open("instrumented_per_module.txt", "r") as file:
        instrumented_per_module = eval(file.read())

    # Invert the mapping
    inverted_mapping = {}
    for module, funcs in instrumented_per_module.items():
        for func in funcs:
            if func not in inverted_mapping:
                inverted_mapping[func] = []
            inverted_mapping[func].append(module)

    # Write the inverted mapping to a file
    with open(cffunctions_positions_file, "w") as file:
        file.write(str(inverted_mapping))


def get_cffunctions():
    """
    Reads the CFFunctionsPositions.txt file and returns a list of functions.
    """

    positions_dict = get_cffunctions_positions()
    return list(positions_dict.keys())


def get_cffunctions_positions():
    """
    Reads the CFFunctionsPositions.txt file and returns a dictionary of
    functions mapped to where they are defined.
    """
    global cffunctions_positions
    if cffunctions_positions is not None:
        return cffunctions_positions

    with open(cffunctions_positions_file, "r") as file:
        cffunctions_positions = eval(file.read())

    return cffunctions_positions

def get_functions_only_folder(folder_name):
    """
    Returns a list of functions that are defined in the given folder.
    """
    cffunctions_positions = get_cffunctions_positions()

    funcs = []
    for func in cffunctions_positions:
        modules = cffunctions_positions[func]

        # check if any module starts with the folder_name
        if any(module.startswith(folder_name) for module in modules):
            funcs.append(func)

    return funcs

def get_functions_only_llvm():
    """
    Returns a list of functions that are defined in the LLVM module.
    """
    return get_functions_only_folder('/home/webmiche/questions/llvm-project/llvm')

def get_functions_only_analysis():
    """
    Returns a list of functions that are defined in the Analysis module.
    """
    return get_functions_only_folder('/home/webmiche/questions/llvm-project/llvm/lib/Analysis')

def prepare_called_funcs_only_llvm(funcs_per_module):
    funcs_to_call = set()
    for module, funcs in funcs_per_module.items():
        if module.startswith('/home/webmiche/questions/llvm-project/llvm'):
            for func in funcs:
                funcs_to_call.add(func)

    prepare_called_funcs(funcs_to_call)

def prepare_called_funcs_only_analysis(funcs_per_module):
    funcs_to_call = set()
    for module, funcs in funcs_per_module.items():
        if module.startswith('/home/webmiche/questions/llvm-project/llvm/lib/Analysis'):
            for func in funcs:
                funcs_to_call.add(func)

    prepare_called_funcs(funcs_to_call)

def prepare_called_funcs_all(funcs_per_module):
    funcs_to_call = set()
    for module, funcs in funcs_per_module.items():
        for func in funcs:
            funcs_to_call.add(func)

    prepare_called_funcs(funcs_to_call)

def prepare_called_funcs(funcs_to_instrument, filename='called_functions.txt'):
    """
    Writes a CF function list for building an instrumented LLVM that only
    instruments these functions. The list is not picked up automatically:
    pass it with -mllvm -cffunction-list=<file> or CFF_FUNCTION_LIST=<file>.
    To choose traced functions without rebuilding, use make_selection.py and
    CFF_SELECT instead.
    """
    with open(filename, 'w') as called_funcs_file:
        for func in funcs_to_instrument:
            called_funcs_file.write(f'{func}\n')
