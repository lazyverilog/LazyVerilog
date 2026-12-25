// lazyverilog patch: spliced into slang's source/text/SourceManager.cpp ahead of
// getColumnNumber() by CMakeLists.txt.  Where the tokens stand that became a part
// of another one, and where that one stands: a `` gives what it joins the location
// of the first part.  The digits of a number (`8'h N`) have none of their own.
void SourceManager::addPasted(SourceLocation part, SourceLocation whole) {
    std::unique_lock lock(mutex);
    pasted.emplace_back(part, whole);
}

std::vector<std::pair<SourceLocation, SourceLocation>> SourceManager::getPasted() const {
    std::shared_lock lock(mutex);
    return pasted;
}

